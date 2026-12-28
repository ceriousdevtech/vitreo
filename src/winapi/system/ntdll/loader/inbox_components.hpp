// SPDX-License-Identifier: LGPL-2.1-only
/// @file inbox_components.hpp
/// @brief System DLLs that Vitreo does not implement and Microsoft publishes
///        for download.
///
/// Every Windows installation since 8.1 has d3dcompiler_47.dll in its system
/// directory, and programs rely on that instead of shipping a copy. Vitreo
/// has no HLSL compiler, so the first time a program loads the DLL and the
/// capsule's system directory lacks it, Microsoft's own file is fetched from
/// the Windows SDK's installer cabinets on download.microsoft.com. The file is
/// installed only when its SHA-256 is the one recorded here. Nothing ships
/// with Vitreo.
///
/// Windows' in-box ICU (icu.dll, 10 1903+) is served the same way from
/// Microsoft's own ICU build on nuget.org: Vitreo's icu.dll
/// forwards to icuuc72.dll / icuin72.dll, which with icudt72.dll come out of
/// Microsoft.ICU.ICU4C.Runtime.win-{x64,x86} 72.1.0.3 (a .nupkg is a ZIP
/// archive). One download installs every component of the package that is
/// missing.
///
/// The Visual C++ runtime (msvcp140.dll, vcruntime140.dll and the rest of the
/// v14 redistributable) is not part of Windows, but programs count on it: a
/// store or an installer put it there, and a program started from its own
/// folder has neither. It comes out of Microsoft's VC_redist.{x64,x86}.exe, a
/// WiX Burn installer (burn_bundle.hpp). A program's own copy comes first, as
/// for every DLL, and its installer replaces older files as on Windows.
///
/// A component can also live outside the system directory (`directory`)
/// and come out of a 7z archive or a cabinet inside one (`archive`,
/// `inner_member`). The .NET Framework 4.8 files (wminet_utils.dll, the
/// Framework's private CRT, everything under %windir%\Microsoft.NET) are not
/// entries here: they belong to the whole .NET Framework 4.8 component,
/// serviced from Microsoft's package (inbox_netfx.hpp), the one source of
/// those files.
#pragma once

#include <vitreo/common.hpp>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::capsule { class Vfs; }

namespace vitreo::winapi::inline ntdll {

/// The container a component is published in.
enum class InboxArchive : u8 {
    Cabinet,   ///< Windows SDK installer cabinet on download.microsoft.com
    Zip,       ///< NuGet package (.nupkg) on api.nuget.org
    SevenZip,  ///< 7z archive, also inside a self-extracting installer
    BurnBundle,  ///< WiX Burn installer; `member` is a cabinet in its payload
};

struct InboxComponent {
    std::string_view dll;       ///< lower-case file name
    bool is_64bit;
    InboxArchive archive;
    std::string_view url;       ///< the download; components sharing it come from one package
    std::string_view member;    ///< the file's name inside the archive
    std::string_view sha256;    ///< lower-case hex of the extracted file
    std::string_view version;   ///< for the log line
    /// When set, `member` is a cabinet inside the archive and this is the
    /// file's name in that cabinet.
    std::string_view inner_member = {};
    /// Guest directory the file belongs in; empty for the system directory
    /// ("C:\Windows\System32", which the VFS maps by process bitness).
    std::string_view directory = {};
    /// Lower-case hex SHA-256 of the download itself, when it is pinned.
    std::string_view archive_sha256 = {};
};

/// The system-directory component for @p dll_name (any case) and bitness,
/// or nullptr.
[[nodiscard]] const InboxComponent* find_inbox_component(std::string_view dll_name,
                                                         bool is_64bit) noexcept;

/// The component that belongs at the full guest path @p guest_path (any
/// case, '\' or '/'), whatever the process bitness, or nullptr. Only
/// components with their own directory are found this way.
[[nodiscard]] const InboxComponent* find_inbox_component_at_path(
    std::string_view guest_path) noexcept;

/// Every component downloaded from the same package as @p component (same
/// URL): those with their own directory, and the system-directory ones of
/// @p component's bitness (that directory depends on the process),
/// @p component included.
[[nodiscard]] std::vector<const InboxComponent*> inbox_package_components(
    const InboxComponent& component);

/// The component's file out of @p archive (its cabinet or package), or
/// nullopt (with @p why set) when the archive does not hold a member with the
/// recorded name and SHA-256.
[[nodiscard]] std::optional<std::vector<u8>> extract_inbox_component(
    const InboxComponent& component, std::span<const u8> archive, std::string& why);

/// Make sure "C:\Windows\System32\<dll_name>" exists for this process's
/// bitness (the VFS maps that to SysWOW64 for a 32-bit process), downloading
/// the component when it is one of the known ones and absent (and with it the
/// package's other absent components). True when the file is there afterwards. A failed download is reported once per process
/// and not retried.
[[nodiscard]] bool ensure_inbox_component(capsule::Vfs& vfs, std::string_view dll_name,
                                          bool is_64bit);

/// Make sure the file at the full guest path @p guest_path exists when it is
/// a known component with its own directory (find_inbox_component_at_path),
/// downloading it (and its package's other absent components) when absent.
/// True when the file is there afterwards.
/// @p is_64bit_process picks which of the package's system-directory
/// components can come along (the system directory the process sees).
[[nodiscard]] bool ensure_inbox_component_at_path(capsule::Vfs& vfs,
                                                  std::string_view guest_path,
                                                  bool is_64bit_process);

}  // namespace vitreo::winapi::ntdll
