// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file machine_identity_registry.hpp
/// @brief The registry's view of the machine name and the system environment.
///
/// Every Windows installation has HKLM\SYSTEM\CurrentControlSet\Control\
/// ComputerName\{ComputerName,ActiveComputerName}, the host name under
/// Services\Tcpip\Parameters and the system variables under Control\Session
/// Manager\Environment. Software that fingerprints the machine reads them
/// directly instead of calling GetComputerName / GetEnvironmentVariable, so
/// they must agree with what those APIs report.

#include <string>
#include <string_view>

namespace vitreo::capsule {
class Registry;
}

namespace vitreo::winapi::inline kernel32 {

class EnvironmentManager;

/// The current hardware profile: what GetCurrentHwProfile reports and what
/// HKLM\SYSTEM\CurrentControlSet\Control\IDConfigDB\Hardware Profiles\0001
/// holds as HwProfileGuid and FriendlyName
/// (tools/oracle_probe/hw_profile_registry_probe: the two agree on Windows).
/// Vitreo's own identifiers; the profile is undocked.
inline constexpr std::u16string_view kHwProfileGuid =
    u"{8F5A2C2E-6A80-4A3B-A39E-56495452554D}";
inline constexpr std::u16string_view kHwProfileName = u"Vitreo Hardware Profile";

/// HKLM\SOFTWARE\Microsoft\Cryptography\MachineGuid: the identifier Windows
/// setup generates once per installation (REG_SZ, a lower-case GUID without
/// braces). A capsule is an installation, so publish_machine_identity creates
/// a random one the first time and leaves it alone afterwards. This returns
/// the value that call found or created (empty before it has run); CryptoAPI
/// builds PP_UNIQUE_CONTAINER from it
/// (tools/oracle_probe/crypt_unique_container_probe).
[[nodiscard]] const std::string& machine_guid() noexcept;

/// Publishes the machine name under ComputerName (the NetBIOS form of
/// @p dns_host_name, as GetComputerName reports it) and Tcpip\Parameters
/// (@p dns_host_name, case kept), and the system environment under
/// Session Manager\Environment with the names and value types Windows uses
/// (tools/oracle_probe/machine_identity_registry.expected). The processor
/// variables follow @p environment, which describes this host; the other
/// system variables are created only when absent, so guest edits persist.
void publish_machine_identity(capsule::Registry& registry, const std::string& dns_host_name,
                              const EnvironmentManager& environment);

} // namespace vitreo::winapi::kernel32
