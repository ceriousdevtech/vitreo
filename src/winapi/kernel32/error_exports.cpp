// SPDX-License-Identifier: LGPL-2.1-only

/// @file error_exports.cpp
/// @brief kernel32 GetLastError / SetLastError exports

#include "winapi/kernel32/error_exports.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Win32 API Thunk Implementations
// =============================================================================

void impl_GetLastError(Marshaler& m) {
    // GetLastError takes no parameters and returns DWORD in EAX
    u64 caller_ret = 0;
    if (auto* cpu = m.cpu()) {
        if (cpu->is_64bit()) {
            auto ret_r = m.memory().read_u64(cpu->sp());
            if (ret_r.is_ok()) caller_ret = ret_r.value();
        } else {
            auto ret_r = m.memory().read_u32(cpu->sp());
            if (ret_r.is_ok()) caller_ret = static_cast<u64>(ret_r.value());
        }
    }
    VITREO_TRACE( "[error] GetLastError(caller_ret=0x%llx) -> %u\n",
                  static_cast<unsigned long long>(caller_ret), g_last_error);
    m.set_return(static_cast<u64>(g_last_error));
}

void impl_SetLastError(Marshaler& m) {
    // SetLastError takes one DWORD parameter (dwErrCode) in RCX
    u32 err_code = static_cast<u32>(m.arg(0));
    u64 caller_ret = 0;
    if (auto* cpu = m.cpu()) {
        if (cpu->is_64bit()) {
            auto ret_r = m.memory().read_u64(cpu->sp());
            if (ret_r.is_ok()) caller_ret = ret_r.value();
        } else {
            auto ret_r = m.memory().read_u32(cpu->sp());
            if (ret_r.is_ok()) caller_ret = static_cast<u64>(ret_r.value());
        }
    }
    VITREO_TRACE( "[error] SetLastError(%u, caller_ret=0x%llx)\n", err_code,
                  static_cast<unsigned long long>(caller_ret));
    set_last_error(err_code);
}

// =============================================================================
// Export Registration
// =============================================================================

namespace {
constexpr ExportRow<void> kErrorExports[] = {
    // GetLastError (0 args, stdcall_bytes=0)
    row<void, impl_GetLastError>("GetLastError", 0, 0),
    // SetLastError (1 arg, stdcall_bytes=4)
    row<void, impl_SetLastError>("SetLastError", 0, 4),
};
}  // namespace

DllExports make_error_exports() {
    DllExports exports;
    exports.entries.reserve(4);
    append_rows(exports, kErrorExports);
    return exports;
}

} // namespace vitreo::winapi::kernel32
