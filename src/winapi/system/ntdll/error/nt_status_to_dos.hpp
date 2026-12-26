#pragma once

/// @file nt_status_to_dos.hpp
/// @brief RtlNtStatusToDosError's NTSTATUS -> Win32 error mapping.

#include <vitreo/common.hpp>

namespace vitreo::winapi::inline ntdll {

/// The Win32 error RtlNtStatusToDosError(NoTeb) returns for @p status, or
/// ERROR_MR_MID_NOT_FOUND (317) when there is none (Learn
/// RtlNtStatusToDosError). Every 32-bit input is measured on Windows
/// (nt_status_to_dos_sweep{32,64}.expected; identical for x86 and x64).
[[nodiscard]] u32 rtl_nt_status_to_dos_error(u32 status) noexcept;

} // namespace vitreo::winapi::inline ntdll
