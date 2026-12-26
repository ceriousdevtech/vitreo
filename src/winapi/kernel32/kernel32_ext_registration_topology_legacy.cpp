// SPDX-License-Identifier: LGPL-2.1-only

/// @file kernel32_ext_registration_topology_legacy.cpp
/// @brief Extended kernel32 export table, part 4 of 9: NUMA topology, CRT probes, legacy file APIs.
///
/// A contiguous slice of the table that create_kernel32_ext_thunks builds
/// (see kernel32_ext_registration.cpp). The slice boundaries follow the
/// table's registration order, which matters: a name registered
/// twice resolves last-wins, and thunk addresses are assigned in
/// registration order. Do not reorder entries or call the parts out of
/// order.

#include "winapi/kernel32/system/processor_topology.hpp"
#include "winapi/kernel32/kernel32_ext_registration_parts.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/locale/locale_string_internal.hpp"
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

#include "winapi/core/export_table.hpp"

#include <string>
#include <thread>
#include <algorithm>
#include <span>
#include <vector>
#include <libproc.h>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

namespace {

// =====================================================================
// NUMA topology. Learn (GetNumaProcessorNode et al): a machine with a
// single node reports node 0 for every processor and a mask covering all
// of them. Vitreo presents one node, so these are exact rather than
// approximate.
// =====================================================================

void kernel32_GetNumaProcessorNode(Marshaler& m) {
    const GuestAddr node_out = m.arg_ptr(1);
    if (node_out == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    (void)m.write_u8(node_out, 0);
    m.set_return(1);
}

void kernel32_GetNumaProcessorNodeEx(Marshaler& m) {
    const GuestAddr node_out = m.arg_ptr(1);
    if (node_out == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    (void)m.write_u16(node_out, 0);
    m.set_return(1);
}

void kernel32_GetNumaNodeProcessorMask(Marshaler& m) {
    const u32 node = static_cast<u32>(m.arg(0)) & 0xFFu;
    const GuestAddr mask_out = m.arg_ptr(1);
    if (mask_out == 0 || node != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    // PULONGLONG on both ABIs.
    (void)m.write_u64(mask_out, processor_topology::processor_mask());
    m.set_return(1);
}

void kernel32_GetNumaNodeProcessorMaskEx(Marshaler& m) {
    const u32 node = static_cast<u32>(m.arg(0)) & 0xFFFFu;
    const GuestAddr affinity_out = m.arg_ptr(1);
    if (affinity_out == 0 || node != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    // GROUP_AFFINITY in the caller's ABI (12 bytes on x86, 16 on x64).
    (void)processor_topology::write_group_affinity(
        m, affinity_out, processor_topology::guest_affinity(m, processor_topology::processor_mask()), 0);
    m.set_return(1);
}

// BOOL GetSystemCpuSetInformation(PSYSTEM_CPU_SET_INFORMATION Information,
//   ULONG BufferLength, PULONG ReturnedLength, HANDLE Process, ULONG Flags)
// Measured (processor_topology_probe "cpuset"): a NULL or short buffer fails
// with ERROR_INSUFFICIENT_BUFFER and the required length; success writes
// the length and leaves the last error alone. No CPU set is allocated to
// any process, so Process changes no flag.
void kernel32_GetSystemCpuSetInformation(Marshaler& m) {
    const GuestAddr information = m.arg_ptr(0);
    const u32 capacity = static_cast<u32>(m.arg(1));
    const GuestAddr length_at = m.arg_ptr(2);
    if (length_at == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const std::vector<u8> sets = processor_topology::cpu_set_information();
    const u32 required = static_cast<u32>(sets.size());
    (void)m.write_u32(length_at, required);
    if (information == 0 || capacity < required) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    if (m.memory().write_bytes(information, reinterpret_cast<const Byte*>(sets.data()), sets.size()).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

// Learn (GetLargePageMinimum): returns 0 when the processor does not
// support large pages, which is the correct answer for a guest whose
// allocator Vitreo backs with ordinary host pages.
void kernel32_GetLargePageMinimum(Marshaler& m) { m.set_return(0); }

// Learn (GetDllDirectoryW): returns the characters copied, or the required
// buffer size including the null when the buffer is too small. The value
// is the one SetDllDirectory / LdrSetDllDirectory stored, shared with the
// loader (ldr_modules_probe "GetDllDirectoryW after_ldr_set n=30 match=1").
void kernel32_GetDllDirectoryW(Marshaler& m, Kernel32ExtManager& mgr) {
    const u32 chars = static_cast<u32>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const ModuleManager* modules = mgr.module_manager();
    const std::string directory =
        modules != nullptr ? modules->dll_directory().value_or(std::string{}) : std::string{};
    const std::vector<u16> wide = utf8_to_utf16(directory);
    const u32 length = static_cast<u32>(wide.size());
    if (buffer == 0 || chars < length + 1) {
        m.set_return(length + 1);  // the size needed, terminator included
        return;
    }
    for (u32 i = 0; i <= length; ++i) {
        (void)m.write_u16(buffer + i * 2, i < length ? wide[i] : 0);
    }
    // An empty directory returns 0, which Windows tells apart from
    // failure by setting ERROR_SUCCESS (measured on Windows 11:
    // last_error_on_success_probe.expected).
    if (length == 0) set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(length);
}

// GetTempPath2W (2 args)
void kernel32_GetTempPath2W(Marshaler& m, Kernel32ExtManager& mgr) {
    // Real Windows accepts (0, NULL) and returns the required
    // buffer size in characters (including terminating NUL).
    // Forward to impl which mirrors GetTempPathW semantics.
    mgr.impl_GetTempPath2W(m);
}

// FreeResource (1 arg, stdcall_bytes=4)
void kernel32_FreeResource(Marshaler& m) { (void)m.arg(0); m.set_return(0u); }

// OpenFile-era HFILE calls on Win32 file handles (ansi_paths.cpp).
void kernel32__lread(Marshaler& m, Kernel32ExtManager& mgr) { mgr.impl__lread(m, false); }
void kernel32__hread(Marshaler& m, Kernel32ExtManager& mgr) { mgr.impl__lread(m, true); }
void kernel32__lwrite(Marshaler& m, Kernel32ExtManager& mgr) { mgr.impl__lwrite(m, false); }
void kernel32__hwrite(Marshaler& m, Kernel32ExtManager& mgr) { mgr.impl__lwrite(m, true); }

// lstrcmpA (2 args, stdcall_bytes=8): CompareStringA(LOCALE_USER_DEFAULT) - 2
// (locale/locale_string.cpp nls_lstrcmp; nls_sort_probe2 LSTR rows).
void kernel32_lstrcmpA(Marshaler& m, Kernel32ExtManager&) {
    m.set_return(static_cast<u64>(static_cast<u32>(nls_lstrcmp(m, true, false))));
}

// OpenFile (3 args, stdcall_bytes=12) -- legacy file open
void kernel32_OpenFile(Marshaler& m, Kernel32ExtManager& mgr) {
    GuestAddr name_ptr = m.arg_ptr(0);
    GuestAddr ofstruct_ptr = m.arg_ptr(1);
    u32 style = static_cast<u32>(m.arg(2));
    if (name_ptr == 0) {
        VITREO_TRACE("[k32ext] OpenFile(NULL, style=0x%x) → HFILE_ERROR\n", style);
        m.set_return(0xFFFFFFFFu); return;
    }
    auto r = m.read_ansi_string(name_ptr);
    if (r.is_err()) {
        VITREO_TRACE("[k32ext] OpenFile(bad ptr, style=0x%x) → HFILE_ERROR\n", style);
        m.set_return(0xFFFFFFFFu); return;
    }
    VITREO_TRACE("[k32ext] OpenFile('%s', style=0x%x)\n", r.value().c_str(), style);

    // OF_EXIST (0x4000) -- just check if file exists, don't open
    if (style & 0x4000) {
        auto stat = mgr.vfs().stat(r.value());
        if (stat.is_err()) { m.set_return(0xFFFFFFFFu); return; }
        if (ofstruct_ptr != 0) {
            (void)mgr.memory().write_u16(ofstruct_ptr + 2, 0);
        }
        m.set_return(1u); // success (non-HFILE_ERROR)
        return;
    }

    // OF_READ=0, OF_WRITE=1, OF_READWRITE=2
    auto am = (style & 0x02) ? capsule::AccessMode::ReadWrite
             : (style & 0x01) ? capsule::AccessMode::Write
             : capsule::AccessMode::Read;
    auto h = mgr.vfs().open(r.value(), am,
                            capsule::ShareMode::ReadWrite,
                            capsule::CreationDisposition::OpenExisting);
    if (h.is_err()) { m.set_return(0xFFFFFFFFu); return; }
    // Fill OFSTRUCT.nErrCode = 0 (success)
    if (ofstruct_ptr != 0) {
        (void)mgr.memory().write_u16(ofstruct_ptr + 2, 0); // nErrCode
    }
    m.set_return(static_cast<u32>(h.value()));
}

// lstrcpynA (3 args, stdcall_bytes=12)
void kernel32_lstrcpynA(Marshaler& m, Kernel32ExtManager& mgr) {
    GuestAddr dst = m.arg_ptr(0);
    GuestAddr src = m.arg_ptr(1);
    i32 max_len = static_cast<i32>(m.arg(2));
    if (max_len <= 0 || dst == 0) { m.set_return(dst); return; }
    i32 i = 0;
    for (; i < max_len - 1; ++i) {
        auto ch = mgr.memory().read_u8(src + static_cast<u32>(i));
        u8 c = ch.is_ok() ? ch.value() : 0;
        (void)mgr.memory().write_u8(dst + static_cast<u32>(i), c);
        if (c == 0) { m.set_return(dst); return; }
    }
    (void)mgr.memory().write_u8(dst + static_cast<u32>(i), 0);
    m.set_return(dst);
}

// lstrcatA (2 args, stdcall_bytes=8)
void kernel32_lstrcatA(Marshaler& m, Kernel32ExtManager& mgr) {
    GuestAddr dst = m.arg_ptr(0);
    GuestAddr src = m.arg_ptr(1);
    if (dst == 0) { m.set_return(dst); return; }
    u32 dst_len = mgr.guest_strlen(dst);
    for (u32 i = 0; ; ++i) {
        auto ch = mgr.memory().read_u8(src + i);
        u8 c = ch.is_ok() ? ch.value() : 0;
        (void)mgr.memory().write_u8(dst + dst_len + i, c);
        if (c == 0) break;
    }
    m.set_return(dst);
}

using K = Kernel32ExtManager;

constexpr ExportRow<K> kTopologyLegacyExports[] = {
    // NUMA topology, CPU sets, ideal processor.
    row<K, kernel32_GetNumaProcessorNode>("GetNumaProcessorNode", 0, 8),
    row<K, kernel32_GetNumaProcessorNodeEx>("GetNumaProcessorNodeEx", 0, 16),
    row<K, kernel32_GetNumaNodeProcessorMask>("GetNumaNodeProcessorMask", 0, 12),
    row<K, kernel32_GetNumaNodeProcessorMaskEx>("GetNumaNodeProcessorMaskEx", 0, 12),
    row<K, kernel32_GetSystemCpuSetInformation>("GetSystemCpuSetInformation", 0, 20),
    row<K, &K::impl_GetThreadIdealProcessorEx>("GetThreadIdealProcessorEx", 0, 8),
    row<K, &K::impl_SetThreadIdealProcessorEx>("SetThreadIdealProcessorEx", 0, 12),
    row<K, kernel32_GetLargePageMinimum>("GetLargePageMinimum", 0, 0),
    row<K, kernel32_GetDllDirectoryW>("GetDllDirectoryW", 0, 8),

    // CRT startup probes (resolved via GetProcAddress at runtime).
    row<K, &K::impl_AreFileApisANSI>("AreFileApisANSI", 0, 0),
    row<K, &K::impl_SetFileApisToANSI>("SetFileApisToANSI", 0, 0),
    row<K, &K::impl_SetFileApisToOEM>("SetFileApisToOEM", 0, 0),
    row<K, &K::impl_GetCurrentPackageId>("GetCurrentPackageId", 0, 8),
    row<K, &K::impl_GetCurrentPackageFullName>("GetCurrentPackageFullName", 0, 8),
    // Learn appmodel.h
    row<K, &K::impl_GetPackageFamilyName>("GetPackageFamilyName", 0, 12),
    row<K, &K::impl_GetPackagePathByFullName>("GetPackagePathByFullName", 0, 12),
    // Also exposed via api-ms-win-core-handle, which Vitreo's api-set
    // resolver maps to kernel32.dll.
    row<K, &K::impl_CompareObjectHandles>("CompareObjectHandles", 0, 8),
    row<K, &K::impl_GetPackagesByPackageFamily>("GetPackagesByPackageFamily", 0, 20),
    row<K, &K::impl_PackageFamilyNameFromId>("PackageFamilyNameFromId", 0, 12),
    row<K, &K::impl_PackageNameAndPublisherIdFromFamilyName>("PackageNameAndPublisherIdFromFamilyName", 0, 20),
    row<K, &K::impl_GetSystemTimePreciseAsFileTime>("GetSystemTimePreciseAsFileTime", 0, 4),
    row<K, &K::impl_SleepConditionVariableCS>("SleepConditionVariableCS", 0, 12),
    row<K, kernel32_GetTempPath2W>("GetTempPath2W", 0, 8),
    row<K, &K::impl_AppPolicyGetProcessTerminationMethod>("AppPolicyGetProcessTerminationMethod", 0, 8),
    row<K, &K::impl_AppPolicyGetThreadInitializationType>("AppPolicyGetThreadInitializationType", 0, 8),

    // Legacy file APIs, string ops, INI profile.
    row<K, &K::impl_GetPrivateProfileIntA>("GetPrivateProfileIntA", 0, 16),
    row<K, &K::impl_WritePrivateProfileStringA>("WritePrivateProfileStringA", 0, 16),
    row<K, kernel32_FreeResource>("FreeResource", 0, 4),
    row<K, &K::impl__lopen>("_lopen", 0, 8),
    row<K, &K::impl__lcreat>("_lcreat", 0, 8),
    row<K, &K::impl__lclose>("_lclose", 0, 4),
    row<K, kernel32__lread>("_lread", 0, 12),
    row<K, kernel32__hread>("_hread", 0, 12),
    row<K, kernel32__lwrite>("_lwrite", 0, 12),
    row<K, kernel32__hwrite>("_hwrite", 0, 12),
    row<K, &K::impl__llseek>("_llseek", 0, 12),
    row<K, &K::impl_WinExec>("WinExec", 0, 8),
    row<K, kernel32_lstrcmpA>("lstrcmpA", 0, 8),
    // GlobalHandle / LocalHandle live with the Global/Local object model
    // (memory/global_local.cpp).
    row<K, kernel32_OpenFile>("OpenFile", 0, 12),
    row<K, kernel32_lstrcpynA>("lstrcpynA", 0, 12),
    row<K, kernel32_lstrcatA>("lstrcatA", 0, 8),
};

}  // namespace

void append_topology_legacy_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    append_rows(exports, kTopologyLegacyExports, mgr);
}

} // namespace vitreo::winapi::kernel32
