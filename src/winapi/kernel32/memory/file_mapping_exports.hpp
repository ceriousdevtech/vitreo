#pragma once

/// @file file_mapping_exports.hpp
/// @brief kernel32 file mapping export tables (WIN32-066)

#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Thunk Registration
// =============================================================================

DllExports create_file_mapping_thunks(FileMappingManager& mgr);

/// Windows 10 placeholder-aware memory APIs that coordinate file mappings
/// with VirtualMemoryManager ownership.
DllExports create_placeholder_mapping_thunks(FileMappingManager& mgr,
                                              VirtualMemoryManager& vmm);

} // namespace vitreo::winapi::kernel32
