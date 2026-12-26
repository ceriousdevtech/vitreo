// SPDX-License-Identifier: LGPL-2.1-only
/// @file host_computer_name.cpp
/// @brief The guest's computer names from the Mac's host name (gethostname).

#include "platform/host_computer_name.hpp"

#include <unistd.h>

#include <array>

namespace vitreo::platform {

namespace {

std::string_view leftmost_label(std::string_view name) {
    const auto dot = name.find('.');
    return dot == std::string_view::npos ? name : name.substr(0, dot);
}

}  // namespace

std::string netbios_name_from_dns_host(std::string_view dns_host) {
    std::string_view label = leftmost_label(dns_host);
    if (label.size() > kMaxComputerNameLength) label = label.substr(0, kMaxComputerNameLength);
    std::string out(label);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

HostComputerName host_computer_name() {
    // POSIX: _POSIX_HOST_NAME_MAX is 255; NUL termination is not guaranteed
    // on truncation, so the buffer keeps one byte the call never writes.
    std::array<char, 257> buf{};
    std::string dns;
    if (::gethostname(buf.data(), buf.size() - 1) == 0) {
        std::string_view label = leftmost_label(std::string_view(buf.data()));
        if (label.size() > kMaxDnsLabelLength) label = label.substr(0, kMaxDnsLabelLength);
        dns.assign(label);
    }
    // A host name is ASCII letters, digits and hyphens (RFC 1123 2.1); macOS
    // builds its own LocalHostName the same way, so any other byte becomes
    // '-'. The names are then identical in every code page and in UTF-16.
    for (char& c : dns) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-';
        if (!ok) c = '-';
    }
    HostComputerName names;
    names.dns_host = dns.empty() ? std::string("localhost") : std::move(dns);
    names.netbios = netbios_name_from_dns_host(names.dns_host);
    return names;
}

}  // namespace vitreo::platform
