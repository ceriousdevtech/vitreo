#pragma once

/// @file sync_exports.hpp
/// @brief kernel32 critical-section, mutex, event and wait entry points and
/// the sync and critical-section export tables (THREAD-002, WIN32-065)

#include <vitreo/common.hpp>
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Win32 Thunk Declarations
// =============================================================================

void impl_InitializeCriticalSection(Marshaler& m, SyncManager& mgr);
void impl_InitializeCriticalSectionAndSpinCount(Marshaler& m, SyncManager& mgr);
void impl_EnterCriticalSection(Marshaler& m, SyncManager& mgr);
void impl_TryEnterCriticalSection(Marshaler& m, SyncManager& mgr);
void impl_LeaveCriticalSection(Marshaler& m, SyncManager& mgr);
void impl_DeleteCriticalSection(Marshaler& m, SyncManager& mgr);
void impl_CreateMutexA(Marshaler& m, SyncManager& mgr);
void impl_CreateMutexW(Marshaler& m, SyncManager& mgr);
void impl_ReleaseMutex(Marshaler& m, SyncManager& mgr);
void impl_CreateEventW(Marshaler& m, SyncManager& mgr);
void impl_CreateEventA(Marshaler& m, SyncManager& mgr);
void impl_CreateEventExW(Marshaler& m, SyncManager& mgr);
void impl_SetEvent(Marshaler& m, SyncManager& mgr);
void impl_ResetEvent(Marshaler& m, SyncManager& mgr);
void impl_WaitForSingleObject(Marshaler& m, SyncManager& mgr);
void impl_WaitForMultipleObjects(Marshaler& m, SyncManager& mgr);
void impl_WaitForMultipleObjectsEx(Marshaler& m, SyncManager& mgr);
void impl_SignalObjectAndWait(Marshaler& m, SyncManager& mgr);

/// Register sync thunks into kernel32
[[nodiscard]] DllExports create_sync_thunks(SyncManager& mgr);

/// The SecurityFactory CreateEvent/CreateMutex use for an lpSecurityAttributes
/// argument: reads its SECURITY_DESCRIPTOR (owner, DACL, SACL labels/audit).
[[nodiscard]] SyncManager::SecurityFactory sync_security_attributes_factory(
    Marshaler& m, GuestAddr attributes);

/// Create thunks for InitializeCriticalSection, Enter/Leave/TryEnter/Delete
DllExports create_critical_section_thunks(CriticalSectionManager& mgr);

} // namespace vitreo::winapi::kernel32
