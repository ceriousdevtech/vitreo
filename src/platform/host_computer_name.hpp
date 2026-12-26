// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file host_computer_name.hpp
/// @brief The guest machine's computer names, taken from the host's name.
///
/// A Windows machine has a DNS host name (one label, case kept, up to 63
/// bytes) and a NetBIOS name derived from it: the OEM form of the DNS host
/// name, upper case, cut to MAX_COMPUTERNAME_LENGTH (15). Microsoft Learn
/// "Computer Names", COMPUTER_NAME_FORMAT, GetComputerNameExW.
///
/// The guest's DNS host name is the leftmost label of the Mac's host name
/// (gethostname(3), what `hostname` prints: "Annas-MacBook-Pro.local" ->
/// "Annas-MacBook-Pro"). The host is asked on every call, never cached, so
/// a rename on the Mac reaches the guest without a restart. The guest has
/// no primary DNS suffix (a workgroup machine), so its DNS domain is empty
/// and its fully qualified name is the DNS host name.

#include <string>
#include <string_view>

namespace vitreo::platform {

struct HostComputerName {
    /// ComputerNameDnsHostname: leftmost label of the host name, case kept.
    std::string dns_host;
    /// ComputerNameNetBIOS: dns_host upper-cased, first 15 bytes.
    std::string netbios;
};

/// MAX_COMPUTERNAME_LENGTH (winbase.h): the NetBIOS name's limit.
inline constexpr std::size_t kMaxComputerNameLength = 15;
/// A DNS label is at most 63 bytes (RFC 1035 2.3.4; Learn "Computer Names").
inline constexpr std::size_t kMaxDnsLabelLength = 63;

/// Reads the host's name now. Bytes outside [A-Za-z0-9-] become '-', so
/// both names are ASCII. A host with no name gives "localhost", the token
/// name gethostname still has to return on Windows.
[[nodiscard]] HostComputerName host_computer_name();

/// The NetBIOS name of an ASCII DNS host name: its leftmost label, letters
/// upper-cased, cut to 15 bytes.
[[nodiscard]] std::string netbios_name_from_dns_host(std::string_view dns_host);

}  // namespace vitreo::platform
