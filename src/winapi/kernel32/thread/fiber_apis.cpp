// SPDX-License-Identifier: LGPL-2.1-only
/// @file fiber_apis.cpp
/// @brief kernel32 FLS and fiber exports (WIN32-072)

#include "winapi/kernel32/thread/thread_exports.hpp"
#include "winapi/system/ntdll/thread/fiber_fls.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Thunk Helpers
// =============================================================================

static void impl_FlsAlloc(Marshaler& m, FlsManager& mgr) {
    // DWORD FlsAlloc(PFLS_CALLBACK_FUNCTION lpCallback)
    GuestAddr cb = m.arg_ptr(0);
    u32 idx = mgr.fls_alloc(cb);
    m.set_return(static_cast<u64>(idx));
}

static void impl_FlsFree(Marshaler& m, FlsManager& mgr) {
    // BOOL FlsFree(DWORD dwFlsIndex)
    u32 index = static_cast<u32>(m.arg(0));
    bool ok = mgr.fls_free(index);
    m.set_return(ok ? 1u : 0u);
}

static void impl_FlsGetValue(Marshaler& m, FlsManager& mgr) {
    // PVOID FlsGetValue(DWORD dwFlsIndex)
    u32 index = static_cast<u32>(m.arg(0));
    u64 val = mgr.fls_get_value(index);
    m.set_return(val);
}

static void impl_FlsGetValue2(Marshaler& m, FlsManager& mgr) {
    // PVOID FlsGetValue2(DWORD dwFlsIndex). Learn: the fast variant performs
    // no error checking and does not touch the last error; measured on
    // Windows 11 it keeps a sentinel even for a NULL value, where FlsGetValue
    // sets ERROR_SUCCESS (last_error_on_success_probe.expected).
    const u32 entry_error = get_last_error();
    u32 index = static_cast<u32>(m.arg(0));
    u64 val = mgr.fls_get_value(index);
    set_last_error(entry_error);
    m.set_return(val);
}

static void impl_FlsSetValue(Marshaler& m, FlsManager& mgr) {
    // BOOL FlsSetValue(DWORD dwFlsIndex, PVOID lpFlsData)
    u32 index = static_cast<u32>(m.arg(0));
    u64 data = m.arg(1);
    bool ok = mgr.fls_set_value(index, data);
    m.set_return(ok ? 1u : 0u);
}

static void impl_ConvertThreadToFiber(Marshaler& m, FlsManager& mgr) {
    // LPVOID ConvertThreadToFiber(LPVOID lpParameter)
    u64 param = m.arg(0);
    u64 addr = mgr.convert_thread_to_fiber(param, m.cpu());
    m.set_return(addr);
}

static void impl_ConvertFiberToThread(Marshaler& m, FlsManager& mgr) {
    // BOOL ConvertFiberToThread(void)
    bool ok = mgr.convert_fiber_to_thread(m.cpu());
    m.set_return(ok ? 1u : 0u);
}

static void impl_IsThreadAFiber(Marshaler& m, FlsManager& mgr) {
    // BOOL IsThreadAFiber(void)
    bool is_fiber = mgr.is_thread_a_fiber();
    m.set_return(is_fiber ? 1u : 0u);
}

static void impl_GetFiberData(Marshaler& m, FlsManager& mgr) {
    // PVOID GetFiberData(void)
    u64 data = mgr.get_fiber_data();
    m.set_return(data);
}

// =============================================================================
// Export Table Factory
// =============================================================================

static void kernel32_CreateFiber(Marshaler& m, FlsManager& mgr) { mgr.create_fiber(m, false); }

static void kernel32_CreateFiberEx(Marshaler& m, FlsManager& mgr) { mgr.create_fiber(m, true); }

static void kernel32_ConvertThreadToFiberEx(Marshaler& m, FlsManager& mgr) { m.set_return(mgr.convert_thread_to_fiber(
            m.arg(0), m.cpu(), static_cast<u32>(m.arg(1)))); }

namespace {
constexpr ExportRow<FlsManager> kFiberFlsExports[] = {
    row<FlsManager, impl_FlsAlloc>("FlsAlloc", 1, 4),
    row<FlsManager, impl_FlsFree>("FlsFree", 2, 4),
    row<FlsManager, impl_FlsGetValue>("FlsGetValue", 3, 4),
    row<FlsManager, impl_FlsGetValue2>("FlsGetValue2", 9, 4),
    row<FlsManager, impl_FlsSetValue>("FlsSetValue", 4, 8),
    row<FlsManager, impl_ConvertThreadToFiber>("ConvertThreadToFiber", 5, 4),
    row<FlsManager, impl_ConvertFiberToThread>("ConvertFiberToThread", 6, 0),
    row<FlsManager, impl_IsThreadAFiber>("IsThreadAFiber", 7, 0),
    row<FlsManager, impl_GetFiberData>("GetFiberData", 8, 0),

    row<FlsManager, kernel32_CreateFiber>("CreateFiber", 0, 12),
    row<FlsManager, kernel32_CreateFiberEx>("CreateFiberEx", 0, 20),
    row<FlsManager, &FlsManager::switch_to_fiber>("SwitchToFiber", 0, 4),
    row<FlsManager, &FlsManager::delete_fiber>("DeleteFiber", 0, 4),
    row<FlsManager, kernel32_ConvertThreadToFiberEx>("ConvertThreadToFiberEx", 0, 8),
};
}  // namespace

DllExports create_fiber_fls_thunks(FlsManager& mgr) {
    DllExports exports;
    exports.entries.reserve(8);
    append_rows(exports, kFiberFlsExports, mgr);
    return exports;
}

} // namespace vitreo::winapi::kernel32
