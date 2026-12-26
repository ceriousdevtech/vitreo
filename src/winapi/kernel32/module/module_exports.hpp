#pragma once

/// @file module_exports.hpp
/// @brief kernel32 module-management entry points and export table

#include <vitreo/common.hpp>
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Win32 Thunk Implementations
// =============================================================================

void impl_GetModuleHandleW(Marshaler& m, ModuleManager& mm);
void impl_GetModuleHandleA(Marshaler& m, ModuleManager& mm);
void impl_GetProcAddress(Marshaler& m, ModuleManager& mm);
void impl_LoadLibraryW(Marshaler& m, ModuleManager& mm);
void impl_LoadLibraryA(Marshaler& m, ModuleManager& mm);
void impl_FreeLibrary(Marshaler& m, ModuleManager& mm);
void impl_GetModuleFileNameW(Marshaler& m, ModuleManager& mm);
void impl_GetModuleFileNameA(Marshaler& m, ModuleManager& mm);

// =============================================================================
// Export Table Factory
// =============================================================================

/// Build DllExports containing the 8 module-management functions.
/// The returned ApiHandlers capture @p mm by reference.
[[nodiscard]] DllExports make_module_exports(ModuleManager& mm);

} // namespace vitreo::winapi::kernel32
