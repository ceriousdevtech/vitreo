// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntdll_registration_loader_function_tables.cpp
/// @brief Extended ntdll export table, part 2 of 11: loader entry points,
///        version queries and the dynamic function-table registrations.
///
/// A contiguous slice of the table that make_ntdll_ext_exports builds
/// (see ntdll_registration.cpp). The slice boundaries follow the table's
/// registration order, which matters: ordinals come from the
/// running `ordinal++` counter and ModuleManager derives the service
/// veneers from entry order. Do not reorder entries or call the parts out
/// of order.

#include "core/pe/os_version.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/ntdll_registration_parts.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/ldr_modules.hpp"

namespace vitreo::winapi::inline ntdll {

namespace {

void ntdll_LdrRegisterDllNotification(Marshaler& m, NtdllExtManager& mgr) {
    GuestAddr cookie = 0;
    const GuestAddr cookie_ptr = m.arg_ptr(3);
    if (cookie_ptr == 0) {
        m.set_return(nt_status::STATUS_INVALID_PARAMETER);
        return;
    }
    const u32 status = mgr.register_dll_notification(
        static_cast<u32>(m.arg(0)), m.arg_ptr(1), m.arg_ptr(2),
        &cookie);
    if (status == 0) (void)m.write_ptr(cookie_ptr, cookie);
    m.set_return(status);
}

void ntdll_LdrUnregisterDllNotification(Marshaler& m, NtdllExtManager& mgr) {
    m.set_return(mgr.unregister_dll_notification(m.arg_ptr(0)));
}

// BOOLEAN RtlGetNtProductType(PNT_PRODUCT_TYPE NtProductType)
// Learn (wdm.h): TRUE with the product type, which is the wProductType
// RtlGetVersion reports (kuser_fields_probe "NtProductType").
void ntdll_RtlGetNtProductType(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(0);
    m.set_return(out != 0 &&
                 m.write_u32(out, pe::kOsProductType).is_ok() ? 1u : 0u);
}

// BOOLEAN RtlAddFunctionTable(PRUNTIME_FUNCTION FunctionTable,
//                             DWORD EntryCount, DWORD64 BaseAddress)
//
// This was a no-op returning TRUE, so a JIT's unwind information was
// accepted and discarded. Registrations now land where the unwinder
// actually looks (ModuleManager).
void ntdll_RtlAddFunctionTable(Marshaler& m, NtdllExtManager& mgr) {
    const GuestAddr table = m.arg_ptr(0);
    const u32 count = static_cast<u32>(m.arg(1));
    const GuestAddr base = static_cast<GuestAddr>(m.arg(2));
    auto* modules = mgr.module_manager();
    if (modules == nullptr) { m.set_return(0); return; }
    const bool ok =
        modules->add_dynamic_function_table(table, count, base);
    VITREO_TRACE("[seh] RtlAddFunctionTable(table=0x%llx count=%u "
                 "base=0x%llx) -> %d\n",
                 static_cast<unsigned long long>(table), count,
                 static_cast<unsigned long long>(base), ok ? 1 : 0);
    m.set_return(ok ? 1u : 0u);
}

// BOOLEAN RtlInstallFunctionTableCallback(DWORD64 TableIdentifier,
//     DWORD64 BaseAddress, DWORD Length, PGET_RUNTIME_FUNCTION_CALLBACK
//     Callback, PVOID Context, PCWSTR OutOfProcessCallbackDll)
//
// How a JIT registers unwind information it resolves ON DEMAND, rather
// than as a fixed table. coreclr uses it for JIT-compiled managed code, so
// without it SEH cannot unwind out of a managed frame and the CLR fails
// its own execution-engine invariants.
void ntdll_RtlInstallFunctionTableCallback(Marshaler& m,
                                           NtdllExtManager& mgr) {
    const GuestAddr identifier = static_cast<GuestAddr>(m.arg(0));
    const GuestAddr base = static_cast<GuestAddr>(m.arg(1));
    const u32 length = static_cast<u32>(m.arg(2));
    const GuestAddr callback = m.arg_ptr(3);
    const GuestAddr context = m.arg_ptr(4);
    // OutOfProcessCallbackDll is for a debugger unwinding this process
    // from outside. There is no such consumer here, so it is ignored
    // rather than refused -- refusing would fail the registration for
    // a caller that merely supplied one.
    (void)m.arg_ptr(5);
    auto* modules = mgr.module_manager();
    if (modules == nullptr) { m.set_return(0); return; }
    const bool ok = modules->add_dynamic_function_table_callback(
        identifier, base, length, callback, context);
    VITREO_TRACE("[seh] RtlInstallFunctionTableCallback(id=0x%llx "
                 "base=0x%llx len=0x%x cb=0x%llx) -> %d\n",
                 static_cast<unsigned long long>(identifier),
                 static_cast<unsigned long long>(base), length,
                 static_cast<unsigned long long>(callback),
                 ok ? 1 : 0);
    m.set_return(ok ? 1u : 0u);
}

void ntdll_RtlDeleteFunctionTable(Marshaler& m, NtdllExtManager& mgr) {
    const GuestAddr id = static_cast<GuestAddr>(m.arg(0));
    auto* modules = mgr.module_manager();
    if (modules == nullptr) { m.set_return(0); return; }
    m.set_return(modules->remove_dynamic_function_table(id) ? 1u : 0u);
}

// NTSTATUS RtlAddGrowableFunctionTable(PVOID* DynamicTable,
//     PRUNTIME_FUNCTION FunctionTable, DWORD EntryCount,
//     DWORD MaximumEntryCount, ULONG_PTR RangeBase, ULONG_PTR RangeEnd)
// https://learn.microsoft.com/en-us/windows/win32/api/winnt/nf-winnt-rtladdgrowablefunctiontable
//
// This used to write the table pointer back as the handle and register
// nothing, so the call reported success while RtlLookupFunctionEntry
// stayed blind to every entry. coreclr registers the unwind info for its
// JIT-compiled managed code this way, and a stack walk that cannot find
// it does not fail loudly -- it produces wrong frames, and the GC then
// scans garbage root addresses.
void ntdll_RtlAddGrowableFunctionTable(Marshaler& m, NtdllExtManager& mgr) {
    const u64 dynamic_table_ptr = m.arg_ptr(0);
    const GuestAddr function_table =
        static_cast<GuestAddr>(m.arg_ptr(1));
    const u32 entry_count = static_cast<u32>(m.arg(2));
    (void)m.arg(3);  // MaximumEntryCount: growth is unbounded here
    const GuestAddr range_base = static_cast<GuestAddr>(m.arg_ptr(4));
    const GuestAddr range_end = static_cast<GuestAddr>(m.arg_ptr(5));
    auto* modules = mgr.module_manager();
    if (dynamic_table_ptr == 0 || function_table == 0 ||
        modules == nullptr ||
        !modules->add_growable_function_table(
            function_table, entry_count, range_base, range_end) ||
        !m.write_ptr(dynamic_table_ptr, function_table)) {
        m.set_return(0xC000000Du);  // STATUS_INVALID_PARAMETER
        return;
    }
    VITREO_TRACE("[seh] RtlAddGrowableFunctionTable(table=0x%llx "
                 "count=%u range=[0x%llx,0x%llx)) -> ok\n",
                 static_cast<unsigned long long>(function_table),
                 entry_count,
                 static_cast<unsigned long long>(range_base),
                 static_cast<unsigned long long>(range_end));
    m.set_return(0);  // STATUS_SUCCESS
}

// NTSTATUS RtlGrowFunctionTable(PVOID DynamicTable, DWORD NewEntryCount)
// The other half of the growable-table contract, and previously absent
// entirely: a caller could register a range but never publish the entries
// it subsequently filled in.
void ntdll_RtlGrowFunctionTable(Marshaler& m, NtdllExtManager& mgr) {
    const GuestAddr identifier = static_cast<GuestAddr>(m.arg_ptr(0));
    const u32 new_count = static_cast<u32>(m.arg(1));
    auto* modules = mgr.module_manager();
    if (modules == nullptr ||
        !modules->grow_dynamic_function_table(identifier, new_count)) {
        m.set_return(0xC000000Du);  // STATUS_INVALID_PARAMETER
        return;
    }
    m.set_return(0);  // STATUS_SUCCESS
}

void ntdll_RtlDeleteGrowableFunctionTable(Marshaler& m,
                                          NtdllExtManager& mgr) {
    const GuestAddr identifier = static_cast<GuestAddr>(m.arg_ptr(0));
    auto* modules = mgr.module_manager();
    if (modules != nullptr) {
        (void)modules->remove_dynamic_function_table(identifier);
    }
    m.set_return(0);
}

// The ordinals here are placeholders: append_loader_function_table_exports
// gives each appended row the next value of the running `ordinal` counter,
// in row order, exactly as each `ordinal++` push did.
constexpr ExportRow<NtdllExtManager> kLoaderFunctionTableExports[] = {
    row<NtdllExtManager, impl_RtlCaptureStackBackTrace>(
        "RtlCaptureStackBackTrace", 0, 16),
    row<NtdllExtManager, ntdll_LdrRegisterDllNotification>(
        "LdrRegisterDllNotification", 0, 16),
    row<NtdllExtManager, ntdll_LdrUnregisterDllNotification>(
        "LdrUnregisterDllNotification", 0, 4),
    // LdrLockLoaderLock(ULONG Flags, ULONG* State, ULONG_PTR* Cookie)
    // x86 stdcall pops 12 bytes; Cookie is pointer-sized on both ABIs for
    // argument passing (ULONG_PTR).
    row<NtdllExtManager, &NtdllExtManager::impl_LdrLockLoaderLock>(
        "LdrLockLoaderLock", 0, 12),
    // LdrUnlockLoaderLock(ULONG Flags, ULONG_PTR Cookie) -- stdcall 8 on x86.
    row<NtdllExtManager, &NtdllExtManager::impl_LdrUnlockLoaderLock>(
        "LdrUnlockLoaderLock", 0, 8),
    // NTSTATUS LdrLoadDll(PWSTR DllPath OPTIONAL, PULONG DllCharacteristics
    //                     OPTIONAL, PUNICODE_STRING DllName, PVOID* DllHandle)
    row<NtdllExtManager, &NtdllExtManager::impl_LdrLoadDll>(
        "LdrLoadDll", 0, 16),
    // NTSTATUS LdrGetProcedureAddress(PVOID, PANSI_STRING, ULONG, PVOID*)
    row<NtdllExtManager, &NtdllExtManager::impl_LdrGetProcedureAddress>(
        "LdrGetProcedureAddress", 0, 16),
    // RtlNtStatusToDosError (1 arg, stdcall_bytes=4)
    row<NtdllExtManager, impl_RtlNtStatusToDosError>(
        "RtlNtStatusToDosError", 0, 4),
    // RtlGetVersion (1 arg, stdcall_bytes=4)
    row<NtdllExtManager, impl_RtlGetVersion>("RtlGetVersion", 0, 4),
    row<NtdllExtManager, ntdll_RtlGetNtProductType>(
        "RtlGetNtProductType", 0, 4),
    // RtlQueryElevationFlags (1 arg, stdcall_bytes=4)
    row<NtdllExtManager, impl_RtlQueryElevationFlags>(
        "RtlQueryElevationFlags", 0, 4),
    row<NtdllExtManager, ntdll_RtlAddFunctionTable>(
        "RtlAddFunctionTable", 0, 12),
    row<NtdllExtManager, ntdll_RtlInstallFunctionTableCallback>(
        "RtlInstallFunctionTableCallback", 0, 24),
    row<NtdllExtManager, ntdll_RtlDeleteFunctionTable>(
        "RtlDeleteFunctionTable", 0, 4),
    row<NtdllExtManager, ntdll_RtlAddGrowableFunctionTable>(
        "RtlAddGrowableFunctionTable", 0, 24),
    row<NtdllExtManager, ntdll_RtlGrowFunctionTable>(
        "RtlGrowFunctionTable", 0, 8),
    row<NtdllExtManager, ntdll_RtlDeleteGrowableFunctionTable>(
        "RtlDeleteGrowableFunctionTable", 0, 4),
};

}  // namespace

void append_loader_function_table_exports(NtdllExtManager& mgr,
                                          DllExports& exports, u16& ordinal) {
    const usize first = exports.entries.size();
    append_rows(exports, kLoaderFunctionTableExports, mgr);
    for (usize i = first; i < exports.entries.size(); ++i) {
        exports.entries[i].ordinal = ordinal++;
    }

    // The rest of the loader module natives, name-only so no ordinal above
    // moves (ldr_modules.cpp).
    append_ldr_module_exports(mgr, exports);
}

} // namespace vitreo::winapi::ntdll
