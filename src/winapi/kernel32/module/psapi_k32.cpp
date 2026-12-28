// SPDX-License-Identifier: LGPL-2.1-only

/// @file psapi_k32.cpp
/// @brief PSAPI K32* exports and process statistics.
///
/// K32EnumProcesses, K32EnumProcessModules(Ex), K32GetModuleBaseName /
/// K32GetModuleFileNameEx / K32GetModuleInformation, K32GetProcessMemoryInfo,
/// K32GetPerformanceInfo, the working-set and page-file queries, and
/// K32GetProcessImageFileName.
///
/// Also GetProcessIoCounters and QueryIdleProcessorCycleTime.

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
#include "ipc/hwnd_registry.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include <vitreo/diagnostics.hpp>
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

#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <filesystem>
#include <limits>
#include <random>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/processor_info.h>
#include <sys/mman.h>
#include "platform/host_hardware.hpp"
#include <mach/mach_time.h>
#include <libproc.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

// ---- Group G: PSAPI K32* ----
void Kernel32ExtManager::impl_K32EnumProcesses(Marshaler& m) {
    // BOOL K32EnumProcesses(DWORD *lpidProcess, DWORD cb, LPDWORD lpcbNeeded)
    // https://learn.microsoft.com/en-us/windows/win32/api/psapi/nf-psapi-enumprocesses
    // Oracle (process_contract_probe.expected): NULL + cb=0 succeeds, writes
    // needed=0, leaves last-error untouched. NULL + cb>0 fails ERROR_NOACCESS.
    const GuestAddr ids = m.arg_ptr(0);
    const u32 cb = static_cast<u32>(m.arg(1));
    const GuestAddr needed = m.arg_ptr(2);
    if (ids == 0) {
        if (cb == 0) {
            if (needed != 0) {
                (void)m.write_u32(needed, 0);
            }
            m.set_return(1);
            return;
        }
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }

    std::vector<u32> pids;
    if (m_process_snapshot_provider) {
        for (const auto& proc : m_process_snapshot_provider()) {
            pids.push_back(proc.pid);
        }
    }
    if (pids.empty()) {
        // Idle (0) and System (4) are always present on Windows; include the
        // guest pid so self-enumeration still finds a match without a host
        // snapshot provider.
        pids.push_back(0);
        pids.push_back(4);
        const u32 self = m_process_manager
            ? m_process_manager->get_current_process_id()
            : ipc::guest_process_id();
        if (self != 0 && self != 4) {
            pids.push_back(self);
        }
    }

    const u32 max_pids = cb / static_cast<u32>(sizeof(u32));
    const u32 to_write = std::min(static_cast<u32>(pids.size()), max_pids);
    for (u32 i = 0; i < to_write; ++i) {
        (void)m.write_u32(ids + i * sizeof(u32), pids[i]);
    }
    // Learn: lpcbNeeded is "The number of bytes returned in the pProcessIds
    // array" -- not the full enumerate size. Callers retry when needed == cb.
    if (needed != 0) {
        (void)m.write_u32(needed, to_write * static_cast<u32>(sizeof(u32)));
    }
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
}

// ---- psapi.dll / K32* process and module queries -------------------------
//
// psapi.dll's EnumProcessModules, GetModuleBaseName*, GetModuleFileNameEx*,
// GetModuleInformation and GetProcessMemoryInfo are forwarders to these K32*
// functions on Windows 7+, so one implementation serves both export names.
// Every rule below that Learn leaves open is measured by
// tools/oracle_probe/s7_psapi_probe.c (.expected / .x86.expected):
//   - access: GetProcessMemoryInfo and GetModuleFileNameEx(hModule NULL)
//     need PROCESS_QUERY_[LIMITED_]INFORMATION; every other query also needs
//     PROCESS_VM_READ; otherwise ERROR_ACCESS_DENIED. A non-process handle
//     (or NULL) is ERROR_INVALID_HANDLE, as is an unknown hModule.
//   - truncation: a name that does not fit copies nSize-1 characters plus
//     NUL and returns nSize; one that fits returns its length. Success
//     leaves the last error untouched.
namespace {

constexpr u32 kProcessVmRead = 0x0010u;
constexpr u32 kProcessQueryInformation = 0x0400u;
constexpr u32 kProcessQueryLimitedInformation = 0x1000u;
// winerror.h; also used by the remote-memory query implementations.
constexpr u32 kErrorPartialCopy = 299;

enum class PsapiProcess { Current, Other, Invalid, AccessDenied };

[[nodiscard]] PsapiProcess classify_psapi_process(HandleTable* handles,
                                                  u64 raw_handle,
                                                  bool needs_vm_read) {
    const Handle handle = static_cast<Handle>(raw_handle);
    if (handle == CURRENT_PROCESS_PSEUDO) return PsapiProcess::Current;
    if (handles == nullptr ||
        handles->get_type(handle) != HandleType::Process) {
        return PsapiProcess::Invalid;
    }
    auto* process = static_cast<ipc::ProcessObject*>(
        handles->get(handle, HandleType::Process));
    if (process == nullptr) return PsapiProcess::Invalid;
    const u32 access = handles->get_access(handle);
    if (access != HandleAccess::All) {
        const bool query = (access & (kProcessQueryInformation |
                                      kProcessQueryLimitedInformation)) != 0;
        const bool vm_read = (access & kProcessVmRead) != 0;
        if (!query || (needs_vm_read && !vm_read)) {
            return PsapiProcess::AccessDenied;
        }
    }
    if (process->pid == ::getpid()) {
        return PsapiProcess::Current;
    }
    return PsapiProcess::Other;
}

bool fail_psapi_handle(PsapiProcess kind) {
    switch (kind) {
    case PsapiProcess::Current:
    case PsapiProcess::Other:
        return false;
    case PsapiProcess::Invalid:
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return true;
    case PsapiProcess::AccessDenied:
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return true;
    }
    return true;
}

bool fail_psapi_target(PsapiProcess kind, const char* api) {
    if (fail_psapi_handle(kind)) return true;
    if (kind == PsapiProcess::Current) return false;
    static std::mutex once_mutex;
    static std::unordered_map<std::string, bool> reported;
    {
        std::lock_guard lock(once_mutex);
        if (!reported[api]) {
            reported[api] = true;
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED psapi!%s: another process's "
                         "memory counters\n", api);
        }
    }
    set_last_error(error_codes::ERROR_ACCESS_DENIED);
    return true;
}

[[nodiscard]] std::optional<ProcessModuleSnapshot> psapi_remote_modules(
    HandleTable& handles, Handle handle, bool caller_is_64bit,
    bool needs_vm_read) {
    auto* target = static_cast<ipc::ProcessObject*>(
        handles.get(handle, HandleType::Process));
    if (target == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return std::nullopt;
    }
    // Windows checks target bitness before the module read. The process
    // handle can supply that startup fact without fetching module details.
    ipc::GuestProcessMetadata metadata;
    if (!caller_is_64bit && target->guest_metadata(metadata) &&
        metadata.is_64bit) {
        set_last_error(kErrorPartialCopy);
        return std::nullopt;
    }
    const u32 access = handles.get_access(handle);
    if (needs_vm_read && access != HandleAccess::All &&
        (access & kProcessVmRead) == 0) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return std::nullopt;
    }
    auto snapshot = !target->exited.load(std::memory_order_acquire)
        ? ipc::remote_module_snapshot(target->pid) : std::nullopt;
    if (!snapshot || snapshot->modules.empty() ||
        (!caller_is_64bit && snapshot->is_64bit)) {
        set_last_error(kErrorPartialCopy);
        return std::nullopt;
    }
    return snapshot;
}

[[nodiscard]] const LoadedModuleSnapshot* find_snapshot_module(
    const ProcessModuleSnapshot& snapshot, GuestAddr module) {
    if (snapshot.modules.empty()) return nullptr;
    if (module == 0) return &snapshot.modules.front();
    auto found = std::find_if(snapshot.modules.begin(), snapshot.modules.end(),
        [module](const auto& candidate) { return candidate.base == module; });
    return found == snapshot.modules.end() ? nullptr : &*found;
}

/// Copy @p units into a caller buffer of @p capacity elements with the
/// measured psapi truncation rule; returns the value the API returns.
template <typename Unit>
u32 copy_psapi_name(Marshaler& m, GuestAddr buffer, u32 capacity,
                    std::vector<Unit> units) {
    const u32 length = static_cast<u32>(units.size());
    const u32 copied = length < capacity ? length : capacity - 1;
    units.resize(copied + 1);
    units[copied] = 0;
    if (buffer == 0 ||
        m.memory().write_bytes(buffer, reinterpret_cast<const Byte*>(units.data()),
                               units.size() * sizeof(Unit)).is_err()) {
        set_last_error(sizeof(Unit) == 1 ? error_codes::ERROR_INVALID_PARAMETER
                                        : kErrorPartialCopy);
        return 0;
    }
    return length < capacity ? length : capacity;
}

[[nodiscard]] std::vector<u8> acp_units(std::string_view utf8) {
    const std::string acp = utf8_to_acp(utf8);
    return std::vector<u8>(acp.begin(), acp.end());
}

[[nodiscard]] std::string_view leaf_name(std::string_view path) {
    const auto slash = path.find_last_of("\\/");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

u32 psapi_write_module_information(Marshaler& m, GuestAddr output,
                                   const LoadedModuleSnapshot& info) {
    bool ok;
    if (m.cpu_is_64bit()) {
        ok = m.memory().write_u64(output, info.base).is_ok() &&
             m.memory().write_u32(output + 8, info.size).is_ok() &&
             m.memory().write_u32(output + 12, 0).is_ok() &&
             m.memory().write_u64(output + 16, info.entry).is_ok();
    } else {
        ok = m.memory().write_u32(output, static_cast<u32>(info.base)).is_ok() &&
             m.memory().write_u32(output + 4, info.size).is_ok() &&
             m.memory().write_u32(output + 8, static_cast<u32>(info.entry)).is_ok();
    }
    if (!ok) set_last_error(error_codes::ERROR_NOACCESS);
    return ok ? 1u : 0u;
}

u32 psapi_get_module_information(Marshaler& m, const ModuleManager* modules,
                                 u32 h_process, GuestAddr h_module,
                                 GuestAddr output, u32 cb) {
    // Measured (s7_psapi_probe): a cb below sizeof(MODULEINFO) is
    // ERROR_INSUFFICIENT_BUFFER; hModule NULL means the main image.
    const u32 required = m.cpu_is_64bit() ? 24u : 12u;
    if (cb < required) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    if (!output) {
        set_last_error(error_codes::ERROR_NOACCESS);
        return 0;
    }
    const ModuleInfo* info = modules
        ? modules->get_module_info_by_handle(h_module) : nullptr;
    if (h_process != 0xffffffffu || !info) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return 0;
    }
    // MODULEINFO size and entry point are defined by the loaded PE header.
    const u64 base = info->base_address;
    const u32 pe_offset = m.memory().read_u32(base + 0x3c).value_or(0);
    const u64 pe = base + pe_offset;
    if (m.memory().read_u16(base).value_or(0) != 0x5a4d ||
        m.memory().read_u32(pe).value_or(0) != 0x4550) {
        set_last_error(error_codes::ERROR_BAD_EXE_FORMAT);
        return 0;
    }
    const u32 size = m.memory().read_u32(pe + 24 + 56).value_or(0);
    const u32 entry_rva = m.memory().read_u32(pe + 24 + 16).value_or(0);
    const u64 entry = entry_rva ? base + entry_rva : 0;
    return psapi_write_module_information(
        m, output, LoadedModuleSnapshot{base, size, entry, {}});
}

} // namespace

std::optional<std::string> Kernel32ExtManager::psapi_module_path(
    Marshaler& m, u64 process, GuestAddr module, bool needs_vm_read) {
    const PsapiProcess kind = classify_psapi_process(
        m_handle_table, process, needs_vm_read);
    if (fail_psapi_handle(kind)) return std::nullopt;
    // The main image of another process is known from the process snapshot
    // (GetModuleFileNameEx(hProcess, NULL) is the documented way to ask).
    if (kind == PsapiProcess::Other && module == 0 && !needs_vm_read) {
        auto image = process_image_path(static_cast<Handle>(process));
        if (image) return image;
    }
    if (kind == PsapiProcess::Other) {
        auto snapshot = psapi_remote_modules(
            *m_handle_table, static_cast<Handle>(process), m.cpu_is_64bit(),
            needs_vm_read);
        if (!snapshot) return std::nullopt;
        const auto* info = find_snapshot_module(*snapshot, module);
        if (info && !info->path.empty()) return info->path;
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return std::nullopt;
    }
    const std::string* path =
        m_module_manager ? m_module_manager->module_path(module) : nullptr;
    if (path == nullptr || path->empty()) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return std::nullopt;
    }
    return *path;
}

void Kernel32ExtManager::psapi_module_base_name(Marshaler& m, bool wide) {
    // DWORD GetModuleBaseName{A,W}(HANDLE, HMODULE, LPTSTR, DWORD nSize)
    // https://learn.microsoft.com/en-us/windows/win32/api/psapi/nf-psapi-getmodulebasenamew
    const u64 process = m.arg(0);
    const GuestAddr module = m.arg_ptr(1);
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 size = m.arg32(3);
    // Measured: nSize 0 returns 0 without touching the last error for W and
    // with ERROR_INVALID_PARAMETER for A.
    if (size == 0) {
        if (!wide) set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    auto path = psapi_module_path(m, process, module, /*needs_vm_read=*/true);
    if (!path) {
        m.set_return(0u);
        return;
    }
    const std::string_view name = leaf_name(*path);
    m.set_return(wide ? copy_psapi_name(m, buffer, size, utf8_to_utf16(name))
                      : copy_psapi_name(m, buffer, size, acp_units(name)));
}

void Kernel32ExtManager::impl_K32GetModuleBaseNameA(Marshaler& m) {
    psapi_module_base_name(m, false);
}

void Kernel32ExtManager::impl_K32GetModuleBaseNameW(Marshaler& m) {
    psapi_module_base_name(m, true);
}

void Kernel32ExtManager::psapi_module_file_name(Marshaler& m, bool wide) {
    // DWORD GetModuleFileNameEx{A,W}(HANDLE, HMODULE, LPTSTR, DWORD nSize)
    // https://learn.microsoft.com/en-us/windows/win32/api/psapi/nf-psapi-getmodulefilenameexw
    const u64 process = m.arg(0);
    const GuestAddr module = m.arg_ptr(1);
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 size = m.arg32(3);
    if (size == 0) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0u);
        return;
    }
    // hModule NULL asks for the process image, which needs only query access.
    auto path = psapi_module_path(m, process, module, /*needs_vm_read=*/module != 0);
    if (!path) {
        m.set_return(0u);
        return;
    }
    m.set_return(wide ? copy_psapi_name(m, buffer, size, utf8_to_utf16(*path))
                      : copy_psapi_name(m, buffer, size, acp_units(*path)));
}

void Kernel32ExtManager::impl_K32GetModuleFileNameExA(Marshaler& m) {
    psapi_module_file_name(m, false);
}

void Kernel32ExtManager::impl_K32GetModuleFileNameExW(Marshaler& m) {
    psapi_module_file_name(m, true);
}

void Kernel32ExtManager::impl_K32EnumProcessModules(Marshaler& m) {
    psapi_enum_process_modules(m, 0);
}

void Kernel32ExtManager::impl_K32EnumProcessModulesEx(Marshaler& m) {
    psapi_enum_process_modules(m, m.arg32(4));
}

void Kernel32ExtManager::psapi_enum_process_modules(Marshaler& m, u32 filter) {
    // BOOL EnumProcessModules(HANDLE hProcess, HMODULE* lphModule, DWORD cb,
    //                         LPDWORD lpcbNeeded)
    // https://learn.microsoft.com/en-us/windows/win32/api/psapi/nf-psapi-enumprocessmodules
    //
    // The contract matters well beyond process inspection: a
    // process-wide symbol search (Mono's mono_dl_lookup_symbol for one)
    // enumerates every module here and GetProcAddresses each. HMODULEs are
    // pointer-sized. The caller's bitness determines the output ABI and
    // whether the extended filter is interpreted (psapi_remote_probe).
    const u64 process = m.arg(0);
    const GuestAddr modules_out = m.arg_ptr(1);
    const u32 cb = m.arg32(2);
    const GuestAddr needed = m.arg_ptr(3);

    const auto kind = classify_psapi_process(
        m_handle_table, process, /*needs_vm_read=*/false);
    if (fail_psapi_handle(kind)) {
        m.set_return(0u);
        return;
    }
    std::optional<ProcessModuleSnapshot> snapshot;
    if (kind == PsapiProcess::Other) {
        snapshot = psapi_remote_modules(
            *m_handle_table, static_cast<Handle>(process), m.cpu_is_64bit(), true);
    } else if (classify_psapi_process(m_handle_table, process, true) ==
               PsapiProcess::AccessDenied) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
    } else {
        snapshot = m_module_manager ? m_module_manager->snapshot_loaded_modules()
                                    : ProcessModuleSnapshot{m.cpu_is_64bit(), {}};
    }
    if (!snapshot) {
        m.set_return(0u);
        return;
    }

    if (m.cpu_is_64bit() && filter != 0) {
        // psapi.h LIST_MODULES_32BIT / LIST_MODULES_64BIT are bits 0 / 1.
        constexpr u32 list_modules_32bit = 0x01;
        constexpr u32 list_modules_64bit = 0x02;
        constexpr u32 list_modules_all = list_modules_32bit | list_modules_64bit;
        filter &= list_modules_all;
        if (filter == 0) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0u);
            return;
        }
        if (!snapshot->is_64bit && (filter & list_modules_64bit) != 0) {
            // Vitreo's 32-bit processes have no native WoW64 loader list.
            static std::once_flag reported;
            std::call_once(reported, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED psapi!EnumProcessModulesEx: "
                             "native WoW64 modules in a 32-bit target\n");
            });
            set_last_error(kErrorPartialCopy);
            m.set_return(0u);
            return;
        }
        if (snapshot->is_64bit && (filter & list_modules_32bit) != 0) {
            set_last_error(kErrorPartialCopy);
            if ((filter & list_modules_64bit) == 0) snapshot->modules.clear();
        }
    }
    const auto& modules = snapshot->modules;
    const u32 handle_size = m.cpu_is_64bit() ? 8u : 4u;
    const u32 writable = std::min(static_cast<u32>(modules.size()),
                                  cb / handle_size);
    for (u32 i = 0; i < writable; ++i) {
        if (m.write_ptr(modules_out + i * handle_size, modules[i].base).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0u);
            return;
        }
    }
    // Measured: a NULL lpcbNeeded faults inside the call (ERROR_NOACCESS),
    // it is not a parameter check.
    if (m.write_u32(needed, static_cast<u32>(modules.size() * handle_size))
            .is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}

void Kernel32ExtManager::impl_K32GetModuleInformation(Marshaler& m) {
    // BOOL GetModuleInformation(HANDLE, HMODULE, LPMODULEINFO, DWORD cb)
    const u64 process = m.arg(0);
    const GuestAddr module = m.arg_ptr(1);
    const GuestAddr output = m.arg_ptr(2);
    const u32 cb = m.arg32(3);
    const auto kind = classify_psapi_process(m_handle_table, process, true);
    if (fail_psapi_handle(kind)) {
        m.set_return(0u);
        return;
    }
    if (kind == PsapiProcess::Other) {
        if (cb < (m.cpu_is_64bit() ? 24u : 12u) || output == 0) {
            set_last_error(cb < (m.cpu_is_64bit() ? 24u : 12u)
                ? error_codes::ERROR_INSUFFICIENT_BUFFER : error_codes::ERROR_NOACCESS);
            m.set_return(0u);
            return;
        }
        auto snapshot = psapi_remote_modules(
            *m_handle_table, static_cast<Handle>(process), m.cpu_is_64bit(), true);
        if (!snapshot) {
            m.set_return(0u);
            return;
        }
        const auto* info = find_snapshot_module(*snapshot, module);
        if (info == nullptr) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0u);
            return;
        }
        m.set_return(psapi_write_module_information(m, output, *info));
        return;
    }
    m.set_return(psapi_get_module_information(
        m, m_module_manager, CURRENT_PROCESS_PSEUDO, module, output, cb));
}
void Kernel32ExtManager::impl_K32GetPerformanceInfo(Marshaler& m) {
    GuestAddr info = m.arg_ptr(0);
    u32 cb = static_cast<u32>(m.arg(1));
    const u32 expected_size = m.cpu_is_64bit() ? 104u : 56u;
    if (info == 0 || cb != expected_size) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    // macOS does not expose Windows commit accounting, kernel paged/nonpaged
    // pools, or a Windows handle count. Returning a zero-filled structure as
    // success fabricates those counters, so fail until a contract-preserving
    // translation is available.
    VITREO_TRACE(
        "[k32ext] K32GetPerformanceInfo: unsupported host translation\n");
    set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    m.set_return(0);
}
void Kernel32ExtManager::impl_K32GetProcessMemoryInfo(Marshaler& m) {
    // BOOL GetProcessMemoryInfo(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD cb)
    // https://learn.microsoft.com/en-us/windows/win32/api/psapi/nf-psapi-getprocessmemoryinfo
    //
    // This used to zero the whole structure and return TRUE. A caller cannot
    // tell that apart from a process genuinely using no memory. WorkingSetSize
    // is what callers read as used physical memory, so a zeroed counter makes
    // a memory-driven allocator believe there is nothing to reclaim.
    //
    // PROCESS_MEMORY_COUNTERS is DWORD cb, DWORD PageFaultCount, then eight
    // SIZE_T; _EX adds PrivateUsage, _EX2 adds PrivateWorkingSetSize and a
    // ULONG64 SharedCommitUsage. Measured sizes (s7_psapi_probe): 72/80/96 on
    // x64, 40/44/56 on x86. Windows writes the largest form that fits in cb
    // and stores that size in cb; a cb below the base form is
    // ERROR_INSUFFICIENT_BUFFER, a NULL buffer ERROR_INVALID_PARAMETER.
    const u64 process = m.arg(0);
    const GuestAddr info = m.arg_ptr(1);
    const u32 cb = m.arg32(2);
    const bool is_64bit = m.cpu_is_64bit();
    const u32 field = is_64bit ? 8u : 4u;
    const u32 base_size = is_64bit ? 72u : 40u;
    const u32 ex_size   = is_64bit ? 80u : 44u;
    const u32 ex2_size  = is_64bit ? 96u : 56u;

    if (cb < base_size) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    if (info == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const PsapiProcess kind = classify_psapi_process(
        m_handle_table, process, /*needs_vm_read=*/false);
    if (fail_psapi_target(kind, "GetProcessMemoryInfo")) {
        m.set_return(0);
        return;
    }

    // Resident size is the right analogue of the Windows working set, and
    // phys_footprint is what macOS itself reports as a process's memory
    // footprint -- the closest thing to Windows' commit charge. Reporting
    // virtual_size instead would be wildly misleading here, because Vitreo
    // reserves a 64 TB guest address space up front.
    u64 working_set = 0, peak_working_set = 0, footprint = 0, private_ws = 0;
    mach_task_basic_info_data_t basic{};
    mach_msg_type_number_t basic_count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&basic), &basic_count) ==
        KERN_SUCCESS) {
        working_set = basic.resident_size;
        peak_working_set = basic.resident_size_max;
    }
    task_vm_info_data_t vm_info{};
    mach_msg_type_number_t vm_count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO,
                  reinterpret_cast<task_info_t>(&vm_info), &vm_count) ==
        KERN_SUCCESS) {
        footprint = vm_info.phys_footprint;
        // Private (anonymous) resident memory: the private part of the
        // working set.
        private_ws = vm_info.internal;
    }
    if (footprint == 0) footprint = working_set;
    if (peak_working_set < working_set) peak_working_set = working_set;
    if (private_ws > working_set) private_ws = working_set;

    u64 page_faults = 0;
    task_events_info_data_t events{};
    mach_msg_type_number_t events_count = TASK_EVENTS_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_EVENTS_INFO,
                  reinterpret_cast<task_info_t>(&events), &events_count) ==
        KERN_SUCCESS) {
        page_faults = static_cast<u64>(events.faults);
    }

    const u32 written = cb >= ex2_size ? ex2_size
                      : cb >= ex_size  ? ex_size
                                       : base_size;
    bool ok = true;
    for (u32 i = 0; i < written && ok; ++i) ok = m.write_u8(info + i, 0).is_ok();
    if (!ok) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    const auto put = [&](u32 offset, u64 value) {
        if (is_64bit) (void)m.write_u64(info + offset, value);
        else (void)m.write_u32(info + offset,
                               static_cast<u32>(std::min<u64>(value, 0xFFFFFFFFull)));
    };
    (void)m.write_u32(info + 0, written);
    (void)m.write_u32(info + 4, static_cast<u32>(
        std::min<u64>(page_faults, 0xFFFFFFFFull)));
    constexpr u32 first = 8u;   // after cb + PageFaultCount, both bitnesses
    put(first + 0 * field, peak_working_set);   // PeakWorkingSetSize
    put(first + 1 * field, working_set);        // WorkingSetSize
    // Quota*PoolUsage are Windows kernel pool accounting with no macOS
    // analogue; zero is the truthful answer rather than an invented number.
    put(first + 6 * field, footprint);          // PagefileUsage
    put(first + 7 * field, footprint);          // PeakPagefileUsage
    if (written >= ex_size) {
        put(first + 8 * field, footprint);      // PrivateUsage
    }
    if (written == ex2_size) {
        put(first + 9 * field, private_ws);     // PrivateWorkingSetSize
        // SharedCommitUsage (ULONG64, 8-aligned) is commit of shared
        // sections; the guest has no pagefile-backed shared commit charge.
        (void)m.write_u64(info + (is_64bit ? 88u : 48u), 0);
    }

    VITREO_TRACE("[psapi] GetProcessMemoryInfo cb=%u -> ws=%llu peak=%llu "
                 "footprint=%llu faults=%llu\n",
                 written, (unsigned long long)working_set,
                 (unsigned long long)peak_working_set,
                 (unsigned long long)footprint,
                 (unsigned long long)page_faults);
    m.set_return(1);
}

// DWORD K32GetProcessImageFileNameA/W(HANDLE hProcess, LPTSTR lpImageFileName,
//                                     DWORD nSize)
// https://learn.microsoft.com/en-us/windows/win32/api/psapi/nf-psapi-getprocessimagefilenamew
void Kernel32ExtManager::impl_K32GetProcessImageFileName(Marshaler& m, bool wide) {
    const auto handle = static_cast<Handle>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 size = m.arg32(2);
    const auto image = process_image_path(handle);
    if (!image) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const auto device_path = win32_to_nt_device_path(m_vfs, *image);
    if (!device_path) {
        // An image outside every drive has no device path to report.
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(0);
        return;
    }
    const std::vector<u16> units = wide ? utf8_to_utf16(*device_path) : std::vector<u16>{};
    const std::string bytes = wide ? std::string{} : utf8_to_acp(*device_path);
    const usize length = wide ? units.size() : bytes.size();
    if (buffer == 0 || size <= length) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    bool ok = true;
    for (usize i = 0; i < length && ok; ++i) {
        ok = wide ? m.write_u16(buffer + i * 2, units[i]).is_ok()
                  : m.write_u8(buffer + i, static_cast<u8>(bytes[i])).is_ok();
    }
    ok = ok && (wide ? m.write_u16(buffer + length * 2, 0).is_ok()
                     : m.write_u8(buffer + length, 0).is_ok());
    if (!ok) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    m.set_return(static_cast<u32>(length));
}

// ===========================================================================
// API-completion slice E (tests/winapi/kernel32/oracle/m1e_kernel32_probe.c,
// expectations in tests/oracle_data/m1e_kernel32_probe{32,64}.expected).
// ===========================================================================

u32 Kernel32ExtManager::query_process_access(u64 handle, bool needs_vm_read,
                                             bool& other) const {
    other = false;
    switch (classify_psapi_process(m_handle_table, handle, needs_vm_read)) {
    case PsapiProcess::Current: return 0;
    case PsapiProcess::Other: other = true; return 0;
    case PsapiProcess::Invalid: return error_codes::ERROR_INVALID_HANDLE;
    case PsapiProcess::AccessDenied: return error_codes::ERROR_ACCESS_DENIED;
    }
    return error_codes::ERROR_INVALID_HANDLE;
}

void Kernel32ExtManager::impl_GetProcessIoCounters(Marshaler& m) {
    // BOOL GetProcessIoCounters(HANDLE hProcess, PIO_COUNTERS lpIoCounters)
    // IO_COUNTERS is six ULONGLONGs (48 bytes, both bitnesses). A
    // PROCESS_QUERY_LIMITED_INFORMATION handle suffices; NULL, an unknown
    // value and a thread handle are ERROR_INVALID_HANDLE (io rows).
    const u64 process = m.arg(0);
    const GuestAddr out = m.arg_ptr(1);
    bool other = false;
    if (const u32 error = query_process_access(process, false, other)) {
        set_last_error(error);
        m.set_return(0);
        return;
    }
    if (other) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!GetProcessIoCounters: "
                                 "another process's I/O counters\n");
        });
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(0);
        return;
    }
    const FileManager::IoCounters c =
        m_file_manager != nullptr ? m_file_manager->io_counters() : FileManager::IoCounters{};
    const u64 values[6] = {c.read_operations, c.write_operations, c.other_operations,
                           c.read_bytes, c.write_bytes, c.other_bytes};
    for (u32 i = 0; i < 6; ++i) {
        if (m_memory.write_u64(out + i * 8u, values[i]).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
    }
    m.set_return(1);
}

namespace {

/// Win32 PAGE_* protection -> the 5-bit memory-manager protection a
/// PSAPI_WORKING_SET_BLOCK carries (1 READONLY, 2 EXECUTE, 3 EXECUTE_READ,
/// 4 READWRITE, 5 WRITECOPY, 6 EXECUTE_READWRITE, 7 EXECUTE_WRITECOPY; +8
/// NOCACHE, +0x18 WRITECOMBINE). 0 for pages that are never in the working
/// set (no access, guard).
u32 working_set_protection(u32 protect) {
    if ((protect & 0x100u) != 0) return 0;  // PAGE_GUARD
    u32 base = 0;
    switch (protect & 0xFFu) {
    case 0x02: base = 1; break;
    case 0x10: base = 2; break;
    case 0x20: base = 3; break;
    case 0x04: base = 4; break;
    case 0x08: base = 5; break;
    case 0x40: base = 6; break;
    case 0x80: base = 7; break;
    default: return 0;
    }
    if ((protect & 0x400u) != 0) base |= 0x18u;       // PAGE_WRITECOMBINE
    else if ((protect & 0x200u) != 0) base |= 0x08u;  // PAGE_NOCACHE
    return base;
}

/// Whether the host page behind guest address `address` is in memory. False
/// for a page the guest may neither read nor execute: its host page is not
/// looked at.
bool page_resident(GuestMemory& memory, u64 address) {
    const usize host_page = static_cast<usize>(::getpagesize());
    const Byte* host = memory.host_ptr(static_cast<GuestAddr>(address), 1);
    if (host == nullptr) host = memory.fetch_ptr(static_cast<GuestAddr>(address), 1);  // PAGE_EXECUTE
    if (host == nullptr) return false;
    const auto at = reinterpret_cast<uintptr_t>(host) & ~(host_page - 1);
    char state = 0;
    return ::mincore(reinterpret_cast<caddr_t>(at), host_page, &state) == 0 &&
           (state & MINCORE_INCORE) != 0;
}

} // namespace

void Kernel32ExtManager::impl_K32QueryWorkingSet(Marshaler& m) {
    // BOOL QueryWorkingSet(HANDLE hProcess, PVOID pv, DWORD cb)
    // PSAPI_WORKING_SET_INFORMATION: ULONG_PTR NumberOfEntries, then one
    // ULONG_PTR block per resident page: Protection:5, ShareCount:3,
    // Shared:1, Reserved:3, VirtualPage (address >> 12).
    // Measured (qws rows): an invalid handle is ERROR_INVALID_HANDLE before
    // anything else; a cb that cannot hold every entry is ERROR_BAD_LENGTH,
    // with NumberOfEntries written when cb can hold it and no entry written.
    const u64 process = m.arg(0);
    const GuestAddr pv = m.arg_ptr(1);
    const u32 cb = static_cast<u32>(m.arg(2));
    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
    bool other = false;
    const u32 access = query_process_access(process, true, other);
    if (access == error_codes::ERROR_INVALID_HANDLE) {
        set_last_error(access);
        m.set_return(0);
        return;
    }

    std::vector<u64> blocks;
    if (access == 0 && !other) {
        VirtualQueryManager vqm(m_memory, m_virtual_memory_manager, m_file_mapping_manager);
        vqm.set_module_manager(m_module_manager);
        u64 addr = 0x10000;
        for (int guard = 0; guard < 1 << 20; ++guard) {
            MemoryBasicInformation info{};
            if (vqm.virtual_query(addr, info) == 0 || info.region_size == 0) break;
            const u64 next = info.base_address + info.region_size;
            const u32 prot = working_set_protection(info.protect);
            if (info.state == 0x1000u /* MEM_COMMIT */ && prot != 0) {
                const bool file_backed = info.type == MEM_IMAGE || info.type == MEM_MAPPED;
                const u32 base_prot = prot & 7u;
                const bool shared = info.type == MEM_MAPPED ||
                    (file_backed && base_prot != 4u && base_prot != 6u);
                for (u64 page = info.base_address; page < next; page += 0x1000) {
                    if (!page_resident(m_memory, page)) continue;
                    u64 block = (page & ~0xFFFull) | prot;
                    if (shared) block |= (1ull << 5) | (1ull << 8);  // ShareCount 1, Shared
                    blocks.push_back(block);
                }
            }
            if (next <= addr) break;
            addr = next;
        }
    }

    const u64 need = static_cast<u64>(ptr) * (blocks.size() + 1);
    if (cb < need || pv == 0) {
        if (pv != 0 && cb >= ptr) {
            if (ptr == 8) (void)m_memory.write_u64(pv, blocks.size());
            else (void)m_memory.write_u32(pv, static_cast<u32>(blocks.size()));
        }
        set_last_error(error_codes::ERROR_BAD_LENGTH);
        m.set_return(0);
        return;
    }
    if (access != 0) {
        set_last_error(access);
        m.set_return(0);
        return;
    }
    if (other) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!K32QueryWorkingSet: "
                                 "another process's working set\n");
        });
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(0);
        return;
    }
    bool ok = ptr == 8 ? m_memory.write_u64(pv, blocks.size()).is_ok()
                       : m_memory.write_u32(pv, static_cast<u32>(blocks.size())).is_ok();
    for (usize i = 0; ok && i < blocks.size(); ++i) {
        const GuestAddr at = pv + static_cast<GuestAddr>((i + 1) * ptr);
        ok = ptr == 8 ? m_memory.write_u64(at, blocks[i]).is_ok()
                      : m_memory.write_u32(at, static_cast<u32>(blocks[i])).is_ok();
    }
    if (!ok) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

void Kernel32ExtManager::impl_K32QueryWorkingSetEx(Marshaler& m) {
    // BOOL QueryWorkingSetEx(HANDLE hProcess, PVOID pv, DWORD cb)
    // pv is an array of PSAPI_WORKING_SET_EX_INFORMATION { PVOID
    // VirtualAddress; PSAPI_WORKING_SET_EX_BLOCK VirtualAttributes; }, one
    // pointer each; cb / sizeof of them are filled in, a remainder is ignored.
    // Measured (query_working_set_ex_probe, x64 = x86): a cb below one entry is
    // ERROR_BAD_LENGTH before anything else, a buffer that cannot be written
    // ERROR_NOACCESS, then the handle: PROCESS_QUERY_(LIMITED_)INFORMATION is
    // enough. VirtualAttributes is 0 for an address that is not committed.
    //   resident:  Valid:1, ShareCount:3, Win32Protection:11 (PAGE_*),
    //              Shared:1 (bit 15), Node:6, Locked:1, LargePage:1, ...
    //   otherwise: Shared for a mapped view, and bit 22 for a page that is in
    //              memory but may not be accessed (PAGE_NOACCESS, PAGE_GUARD).
    // Residency is the host's, so pages come and go in 16 KB groups; a shared
    // page's ShareCount is 1 whatever else maps it. Bit 22 stays 0 for a
    // PAGE_NOACCESS or PAGE_GUARD page (page_resident does not look there).
    constexpr u64 kValid = 1, kShareCountOne = 1u << 1, kShared = 1u << 15, kInMemory = 1u << 22;
    const u64 process = m.arg(0);
    const GuestAddr pv = m.arg_ptr(1);
    const u32 cb = m.arg32(2);
    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
    const u32 count = cb / (2 * ptr);
    const auto fail = [&m](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    if (count == 0) return fail(error_codes::ERROR_BAD_LENGTH);
    if (pv == 0 || !m_memory.is_range_writable(pv, usize{count} * 2 * ptr, m.cpu_is_64bit())) {
        return fail(error_codes::ERROR_NOACCESS);
    }
    bool other = false;
    if (const u32 error = query_process_access(process, false, other)) return fail(error);
    if (other) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!K32QueryWorkingSetEx: "
                                 "another process's working set\n");
        });
        return fail(error_codes::ERROR_ACCESS_DENIED);
    }
    VirtualQueryManager vqm(m_memory, m_virtual_memory_manager, m_file_mapping_manager);
    vqm.set_module_manager(m_module_manager);
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr entry = pv + static_cast<GuestAddr>(i) * 2 * ptr;
        const u64 address = ptr == 8 ? m_memory.read_u64(entry).value_or(0)
                                     : m_memory.read_u32(entry).value_or(0);
        MemoryBasicInformation info{};
        u64 attributes = 0;
        if (vqm.virtual_query(address, info) != 0 && info.state == 0x1000u /* MEM_COMMIT */) {
            const u32 access = info.protect & 0xFFu;
            const bool accessible = access != 0x01u && (info.protect & 0x100u /* PAGE_GUARD */) == 0;
            const bool written_copy = access == 0x04u || access == 0x40u;
            const bool resident = page_resident(m_memory, address);
            if (resident && accessible) {
                attributes = kValid | (static_cast<u64>(info.protect & 0x7FFu) << 4);
                if (info.type == MEM_MAPPED || (info.type == MEM_IMAGE && !written_copy)) {
                    attributes |= kShareCountOne | kShared;
                }
            } else {
                if (info.type == MEM_MAPPED) attributes |= kShared;
                if (resident) attributes |= kInMemory;
            }
        }
        const bool ok = ptr == 8 ? m_memory.write_u64(entry + ptr, attributes).is_ok()
                                 : m_memory.write_u32(entry + ptr, static_cast<u32>(attributes)).is_ok();
        if (!ok) return fail(error_codes::ERROR_NOACCESS);
    }
    m.set_return(1);
}

void Kernel32ExtManager::impl_K32EnumPageFiles(Marshaler& m, bool wide) {
    // BOOL EnumPageFilesW/A(PENUM_PAGE_FILE_CALLBACKW/A pCallback, LPVOID pContext)
    // Callback: BOOL (LPVOID pContext, PENUM_PAGE_FILE_INFORMATION, LPCWSTR/LPCSTR).
    // ENUM_PAGE_FILE_INFORMATION: DWORD cb, DWORD Reserved, SIZE_T TotalSize,
    // TotalInUse, PeakUsage (pages); cb 0x14 x86 / 0x20 x64. Windows names
    // its page file "C:\pagefile.sys" (pagefile rows). The backing store of
    // this machine is the host's swap (vm.swapusage), reported in 4 KiB
    // pages under that name; no swap configured means no callback. macOS
    // keeps no peak, so PeakUsage is the highest use this process has seen.
    // A callback returning FALSE stops the enumeration; the result is TRUE.
    const GuestAddr callback = m.arg_ptr(0);
    const u64 context = m.arg(1);
    if (callback == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    xsw_usage swap{};
    usize len = sizeof(swap);
    if (::sysctlbyname("vm.swapusage", &swap, &len, nullptr, 0) != 0) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        m.set_return(0);
        return;
    }
    if (swap.xsu_total == 0) {
        m.set_return(1);
        return;
    }
    if (!m_guest_call) {
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0);
        return;
    }
    static std::atomic<u64> peak_pages{0};
    const u64 total = swap.xsu_total / 4096u;
    const u64 used = swap.xsu_used / 4096u;
    u64 peak = peak_pages.load();
    while (used > peak && !peak_pages.compare_exchange_weak(peak, used)) {}
    peak = std::max(peak, used);

    bool from_vmm = false;
    const GuestAddr scratch = copy_file_scratch_alloc(m, from_vmm);
    if (scratch == 0) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        m.set_return(0);
        return;
    }
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr info = scratch;
    const GuestAddr name = scratch + 0x40;
    (void)m_memory.write_u32(info, x64 ? 0x20u : 0x14u);
    (void)m_memory.write_u32(info + 4, 0);
    const u64 fields[3] = {total, used, peak};
    for (u32 i = 0; i < 3; ++i) {
        if (x64) (void)m_memory.write_u64(info + 8 + i * 8, fields[i]);
        else (void)m_memory.write_u32(info + 8 + i * 4, static_cast<u32>(fields[i]));
    }
    static constexpr char kName[] = "C:\\pagefile.sys";
    for (usize i = 0; i <= sizeof(kName) - 1; ++i) {
        const u8 c = static_cast<u8>(kName[i]);
        if (wide) (void)m_memory.write_u16(name + i * 2, c);
        else (void)m_memory.write_u8(name + i, c);
    }
    const u64 args[3] = {context, info, name};
    (void)m_guest_call(callback, args, 3, x64);
    copy_file_scratch_free(m, scratch, from_vmm);
    m.set_return(1);
}

void Kernel32ExtManager::impl_QueryIdleProcessorCycleTime(Marshaler& m, bool ex) {
    // BOOL QueryIdleProcessorCycleTime(PULONG BufferLength, PULONG64 Buffer)
    // BOOL QueryIdleProcessorCycleTimeEx(USHORT Group, PULONG, PULONG64)
    // One ULONG64 per processor: cycles its idle thread has run. Measured
    // (idle rows): a NULL buffer is a successful size query; a zero length
    // with a buffer is ERROR_INSUFFICIENT_BUFFER; any other short length is
    // ERROR_BAD_LENGTH after filling the entries that fit; a long one
    // succeeds; the needed size is always stored. A group other than 0 is
    // ERROR_INVALID_PARAMETER with the length untouched.
    // The host's per-CPU idle ticks (host_processor_info) at the reported
    // time-stamp-counter rate give the cycle counts.
    const u32 shift = ex ? 1u : 0u;
    if (ex && (m.arg(0) & 0xFFFFu) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const GuestAddr length_ptr = m.arg_ptr(shift);
    const GuestAddr buffer = m.arg_ptr(shift + 1);
    const auto& hw = platform::host_hardware();
    const u32 count = std::max<u32>(1u, static_cast<u32>(hw.cpu.processors.size()));
    const u32 need = count * 8u;
    auto length = m_memory.read_u32(length_ptr);
    if (length.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    const u32 given = length.value();
    (void)m_memory.write_u32(length_ptr, need);
    if (buffer == 0) {
        m.set_return(1);
        return;
    }
    if (given == 0) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }

    std::vector<u64> idle(count, 0);
    natural_t cpus = 0;
    processor_info_array_t info = nullptr;
    mach_msg_type_number_t info_count = 0;
    if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &cpus, &info,
                            &info_count) == KERN_SUCCESS) {
        const auto* load = reinterpret_cast<const processor_cpu_load_info_data_t*>(info);
        const long ticks_per_second = ::sysconf(_SC_CLK_TCK) > 0 ? ::sysconf(_SC_CLK_TCK) : 100;
        const u64 hz = platform::host_max_core_hz();
        for (u32 i = 0; i < count && i < cpus; ++i) {
            const u64 ticks = load[i].cpu_ticks[CPU_STATE_IDLE];
            idle[i] = static_cast<u64>(static_cast<long double>(ticks) * hz /
                                       static_cast<long double>(ticks_per_second));
        }
        (void)vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(info),
                            info_count * sizeof(integer_t));
    }
    const u32 fit = std::min(given, need) / 8u;
    for (u32 i = 0; i < fit; ++i) {
        if (m_memory.write_u64(buffer + i * 8u, idle[i]).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
    }
    if (given < need) {
        set_last_error(error_codes::ERROR_BAD_LENGTH);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

}  // namespace vitreo::winapi::kernel32
