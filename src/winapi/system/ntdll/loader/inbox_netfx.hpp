// SPDX-License-Identifier: LGPL-2.1-only
/// @file inbox_netfx.hpp
/// @brief The .NET Framework 4.8 that is part of every Windows 10 2004
///        (build 19041, the identity a capsule presents), installed from
///        Microsoft's own servicing package on demand.
///
/// Windows 10 1903+ carries .NET Framework 4.8 as OS components (Learn,
/// "Determine which .NET Framework versions are installed": 4.8 is the
/// version of 19041; 4.8.1 is in-box only from Windows 11 22H2). Vitreo does
/// not ship it. The first time a program needs it, Microsoft's .NET Framework
/// 4.8 offline installer (NDP48-x86-x64-AllOS-ENU.exe,
/// download.microsoft.com) is downloaded and SHA-256 checked, its 7z archive
/// yields x64-Windows10.0-KB4486153-x64.cab (SHA-256 checked too), the
/// Windows 10 x64 servicing package that carries both the 64-bit and the
/// 32-bit (x86 / wow64 components) Framework, and that package is serviced
/// into the capsule (winapi/system/servicing/cbs_install.hpp) as a Windows 10
/// Enterprise x64 desktop applies it. Nothing is bundled or
/// hand-copied.
///
/// "Needs it" is: any mscoree export being called (the shim binding a
/// runtime), a guest registry open, create or RegGetValue under
/// SOFTWARE\Microsoft\NET Framework Setup or SOFTWARE\Microsoft\.NETFramework
/// (either view), or a LoadLibrary by full path under %windir%\Microsoft.NET.
/// A program that only opens or lists the Framework's files does not
/// trigger it (recorded gap). The servicing\Packages .mum of the package is
/// the installed mark.
#pragma once

#include <string_view>

namespace vitreo::capsule {
class Vfs;
class Registry;
}  // namespace vitreo::capsule

namespace vitreo::winapi::inline ntdll {

/// The capsule has the package installed.
[[nodiscard]] bool netfx48_installed(capsule::Vfs& vfs);

/// Install it when absent. True when it is installed afterwards. A failure is
/// reported once and not retried in this process. Serialised across the
/// capsule's processes.
bool ensure_netfx48(capsule::Vfs& vfs, capsule::Registry& registry);

/// The process's registry, for installs the loader starts
/// (ensure_netfx48_for_path), which has no registry of its own.
void set_netfx48_registry(capsule::Registry* registry) noexcept;

/// Install it when @p guest_path is under %windir%\Microsoft.NET and the
/// registry is set; true when it is installed afterwards.
bool ensure_netfx48_for_path(capsule::Vfs& vfs, std::string_view guest_path);

/// @p physical_path (a registry path, root name first, '\'-separated, any
/// case, e.g. "HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Microsoft\.NETFramework")
/// is in the .NET Framework's part of the registry.
[[nodiscard]] bool is_netfx_registry_path(std::wstring_view physical_path) noexcept;

}  // namespace vitreo::winapi::ntdll
