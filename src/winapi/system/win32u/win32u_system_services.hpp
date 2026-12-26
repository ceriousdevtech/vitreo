// SPDX-License-Identifier: LGPL-2.1-only

/// @file win32u_system_services.hpp
/// @brief win32u.dll's exports and which of them are win32k system services.
///
/// win32u.dll is the user-mode end of the win32k service table, as ntdll is
/// of the executive's. Each service export is a stub of ntdll's shape that
/// loads a number with table index 1 (0x1000 + n) and enters the kernel; the
/// stubs are contiguous, 32 bytes apart on x64, and numbered in address
/// order (tools/oracle_probe/win32u_service_layout_probe, Windows 11
/// 10.0.26200: 1498 x64 and 1496 WoW64 stubs, no two sharing an address).
/// The numbers themselves are that build's and follow no naming rule, so,
/// like Vitreo's ntdll, a service's number here is its rank in name order.
///
/// The export list is generated from the probe's listings
/// (tools/oracle_probe/win32u_exports_generate.py).

#pragma once

#include <vitreo/common.hpp>

#include <algorithm>
#include <iterator>
#include <span>
#include <string_view>

namespace vitreo::winapi::inline win32u {

/// A service number's table index is bits 12-13: 0 is ntdll's table, 1 is
/// win32u's.
inline constexpr u32 kNativeServiceIndexBits = 12;
inline constexpr u32 kWin32kServiceTable = 1;
inline constexpr u32 kWin32kServiceBase =
    kWin32kServiceTable << kNativeServiceIndexBits;

enum class Win32uExportKind : u8 {
    Absent,  ///< not exported at this bitness
    Stub,    ///< a system-service stub
    Code,    ///< an ordinary function in the image
    Data,    ///< a data export
};

struct Win32uExport {
    std::string_view name;
    Win32uExportKind x64;
    Win32uExportKind x86;
    /// The x86 stub's `ret n` operand (or a decorated name's "@n"); -1 when
    /// the probe does not give it.
    i16 x86_stdcall_bytes;

    [[nodiscard]] constexpr Win32uExportKind kind(bool is_64bit) const {
        return is_64bit ? x64 : x86;
    }
};

/// Every win32u.dll export name, sorted by name.
[[nodiscard]] inline std::span<const Win32uExport> win32u_exports() {
    using enum Win32uExportKind;
    static constexpr Win32uExport kExports[] = {
#define WIN32U_EXPORT(name, x64, x86, bytes) {name, x64, x86, bytes},
#include "winapi/system/win32u/win32u_exports.inc"
#undef WIN32U_EXPORT
    };
    return kExports;
}

/// True when @p name is a win32u.dll system-service stub at this bitness.
[[nodiscard]] inline bool is_win32u_system_service(std::string_view name,
                                                   bool is_64bit) {
    const auto exports = win32u_exports();
    const auto it = std::lower_bound(
        exports.begin(), exports.end(), name,
        [](const Win32uExport& entry, std::string_view key) {
            return entry.name < key;
        });
    return it != exports.end() && it->name == name &&
           it->kind(is_64bit) == Win32uExportKind::Stub;
}

}  // namespace vitreo::winapi::win32u
