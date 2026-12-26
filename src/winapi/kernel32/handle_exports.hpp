#pragma once

/// @file handle_exports.hpp
/// @brief kernel32 CloseHandle entry point and handle export table

#include <vitreo/common.hpp>
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// CloseHandle Implementation
// =============================================================================

/// Implementation of CloseHandle Win32 API
///
/// BOOL WINAPI CloseHandle(HANDLE hObject);
///
/// Closes an open object handle. The object handle can identify:
/// - File
/// - File mapping
/// - Process
/// - Thread
/// - Event
/// - Mutex
/// - Semaphore
/// - Named pipe
/// - Timer
/// - etc.
///
/// @param m Marshaler for argument/return value handling
/// @param table HandleTable to use for handle management
///
/// Return value (via marshaler):
/// - TRUE (1) if the function succeeds
/// - FALSE (0) if the function fails (GetLastError will have error code)
void impl_CloseHandle(Marshaler& m, HandleTable& table);

// =============================================================================
// Export Registration
// =============================================================================

/// Build the DllExports table for handle management APIs
/// @param ht HandleTable instance to bind into thunk closures
/// @return DllExports with CloseHandle entry
DllExports make_handle_exports(HandleTable& ht);

} // namespace vitreo::winapi::kernel32
