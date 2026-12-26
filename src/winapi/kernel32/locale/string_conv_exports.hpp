#pragma once

/// @file string_conv_exports.hpp
/// @brief kernel32 MultiByteToWideChar / WideCharToMultiByte entry points and
/// export table (WIN32-034)

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Win32 API Thunk Implementations
// =============================================================================

/// Thunk for MultiByteToWideChar
void impl_MultiByteToWideChar(Marshaler& m);

/// Thunk for WideCharToMultiByte
void impl_WideCharToMultiByte(Marshaler& m);

// =============================================================================
// DLL Export Table
// =============================================================================

/// Build the export table for string conversion functions.
[[nodiscard]] DllExports make_string_conv_exports();

} // namespace vitreo::winapi::kernel32
