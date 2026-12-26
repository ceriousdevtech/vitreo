#pragma once

/// @file error_exports.hpp
/// @brief kernel32 GetLastError / SetLastError entry points and export table

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Win32 API Thunk Implementations
// =============================================================================

/// Implementation of GetLastError
/// DWORD WINAPI GetLastError(void);
/// 
/// Returns the error code in EAX via Marshaler.
void impl_GetLastError(Marshaler& m);

/// Implementation of SetLastError
/// VOID WINAPI SetLastError(DWORD dwErrCode);
/// 
/// Reads dwErrCode from the stack (first argument) via Marshaler.
void impl_SetLastError(Marshaler& m);

/// Build the DllExports table for error management APIs
/// @return DllExports with GetLastError/SetLastError entries
DllExports make_error_exports();

} // namespace vitreo::winapi::kernel32
