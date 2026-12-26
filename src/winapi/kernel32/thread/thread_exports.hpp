#pragma once

/// @file thread_exports.hpp
/// @brief kernel32 thread and fiber export tables (THREAD-001, WIN32-072)

#include "winapi/system/ntdll/thread/fiber_fls.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Thunk Registration
// =============================================================================

/// Register thread thunks into kernel32
DllExports create_thread_thunks(ThreadManager& mgr);

DllExports create_fiber_fls_thunks(FlsManager& mgr);

} // namespace vitreo::winapi::kernel32
