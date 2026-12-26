// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file rtl_staples_internal.hpp
/// @brief Private to rtl_staples*.cpp: the shared table context and the
///        per-file row tables make_rtl_staples_exports appends.

#include "winapi/system/ntdll/rtl_staples.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

#include <span>

namespace vitreo::winapi::inline ntdll {

struct RtlStaplesCtx {
    NtdllExtManager* mgr{nullptr};
    RtlStaplesServices services;
};

namespace rtl_staples {

inline constexpr u32 kStatusSuccess = 0x00000000u;
inline constexpr u32 kStatusTimeout = 0x00000102u;
inline constexpr u32 kStatusBreakpoint = 0x80000003u;
inline constexpr u32 kStatusNotMappedView = 0xC0000019u;
inline constexpr u32 kStatusAccessViolation = 0xC0000005u;
inline constexpr u32 kStatusInvalidCid = 0xC000000Bu;
inline constexpr u32 kStatusInvalidParameter = 0xC000000Du;
inline constexpr u32 kStatusNoMemory = 0xC0000017u;
inline constexpr u32 kStatusBufferTooSmall = 0xC0000023u;
inline constexpr u32 kStatusObjectNameInvalid = 0xC0000033u;
inline constexpr u32 kStatusNotImplemented = 0xC0000002u;
inline constexpr u32 kStatusNameTooLong = 0xC0000106u;
inline constexpr u32 kStatusInvalidParameter2 = 0xC00000F0u;
inline constexpr u32 kStatusInvalidParameter3 = 0xC00000F1u;
inline constexpr u32 kStatusSxsMultipleDeactivation = 0xC0150011u;

/// One `[vitreo] UNIMPLEMENTED ntdll!<api>: <what>` line per (api, what).
void unimplemented_once(const char* api, const char* what);

/// Raise STATUS_ACCESS_VIOLATION in the guest for an access the Windows
/// routine performs without probing (the caller then returns).
inline void fault(Marshaler& m, bool write, GuestAddr address) {
    (void)m.raise_access_violation(write, address);
}

[[nodiscard]] inline u32 ptr_size(const Marshaler& m) { return m.cpu_is_64bit() ? 8u : 4u; }

std::span<const ExportRow<RtlStaplesCtx>> generic_table_rows();
std::span<const ExportRow<RtlStaplesCtx>> debug_buffer_rows();
std::span<const ExportRow<RtlStaplesCtx>> dos_path_rows();

}  // namespace rtl_staples

}  // namespace vitreo::winapi::ntdll
