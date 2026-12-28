#pragma once

/// @file kernel32_export_surface.hpp
/// @brief kernel32.dll's guest-visible export names are exactly Windows'.
///
/// Vitreo assembles kernel32's table from every family that implements a
/// kernel32-era API, and some of those families also implement names that
/// Windows publishes only in KernelBase or another DLL (WaitOnAddress,
/// PathCch*, VirtualAlloc2, GetFileVersionInfo*, Wer*, the x64
/// Interlocked*). A guest that probes kernel32 for such a name must get NULL,
/// as on Windows: a program may ask GetProcAddress(kernel32, "WaitOnAddress")
/// and only initialise its condition-variable fallback when that fails.

#include "winapi/core/thunk_registry.hpp"

#include <span>
#include <string_view>

namespace vitreo::winapi::inline kernel32 {

/// The names Windows 11's kernel32.dll exports for @p is64 (dumpbin
/// /exports, forwarders included; tools/gen_windows_export_names.py).
[[nodiscard]] std::span<const char* const> windows_kernel32_export_names(bool is64);

/// Mark every entry of @p k32 whose name the real kernel32.dll of that
/// bitness does not export as internal: still a target for the KernelBase
/// copies and Vitreo's own lookups, absent from GetProcAddress, import
/// binding and the synthesized export directory. Vitreo's private
/// `__vitreo_` gateways are left as they are. Returns how many were hidden.
usize hide_names_windows_kernel32_lacks(DllExports& k32, bool is64);

}  // namespace vitreo::winapi::inline kernel32
