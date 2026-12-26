#pragma once

/// @file hresult.hpp
/// @brief HRESULT_FROM_WIN32, the one shared definition.
///
/// Lives under include/vitreo so every WinAPI target can reach it without a
/// new target dependency.

#include "vitreo/types.hpp"

namespace vitreo {

/// FACILITY_WIN32 (winerror.h).
inline constexpr u32 kFacilityWin32 = 7;

/// HRESULT_FROM_WIN32 (winerror.h):
///   (HRESULT)(x) <= 0 ? (HRESULT)(x)
///                     : (HRESULT)(((x) & 0x0000FFFF) | (FACILITY_WIN32 << 16) | 0x80000000)
/// Zero and values that already have the failure bit set pass through
/// unchanged; any other value keeps its low 16 bits under FACILITY_WIN32.
[[nodiscard]] constexpr u32 hresult_from_win32(u32 error) noexcept {
    return static_cast<i32>(error) <= 0
               ? error
               : ((error & 0x0000FFFFu) | (kFacilityWin32 << 16) | 0x80000000u);
}

static_assert(hresult_from_win32(0u) == 0u, "ERROR_SUCCESS is S_OK");
static_assert(hresult_from_win32(5u) == 0x80070005u, "ERROR_ACCESS_DENIED is E_ACCESSDENIED");
static_assert(hresult_from_win32(0xFFFFu) == 0x8007FFFFu, "the whole low word is the code");
static_assert(hresult_from_win32(0x10005u) == 0x80070005u, "bits above the low word are dropped");
static_assert(hresult_from_win32(0x80070005u) == 0x80070005u, "a failure HRESULT passes through");

} // namespace vitreo
