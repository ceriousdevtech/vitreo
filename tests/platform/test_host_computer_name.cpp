// SPDX-License-Identifier: LGPL-2.1-only
#include "platform/host_computer_name.hpp"

#include <gtest/gtest.h>

#include <unistd.h>

namespace vitreo::platform {
namespace {

// COMPUTER_NAME_FORMAT (Microsoft Learn): the NetBIOS name "may be a
// truncated version of the DNS host name", e.g. "corporate-mail-server"
// -> "corporate-mail-"; Computer Names: upper case by convention, at most
// MAX_COMPUTERNAME_LENGTH (15); DnsHostnameToComputerName maps the leftmost
// label only.
TEST(HostComputerName, NetbiosFromDnsHost) {
    EXPECT_EQ(netbios_name_from_dns_host("corporate-mail-server"), "CORPORATE-MAIL-");
    EXPECT_EQ(netbios_name_from_dns_host("corporate-mail-server.microsoft.com"), "CORPORATE-MAIL-");
    EXPECT_EQ(netbios_name_from_dns_host("tiny11"), "TINY11");
    EXPECT_EQ(netbios_name_from_dns_host("Annas-MBP.local"), "ANNAS-MBP");
    EXPECT_EQ(netbios_name_from_dns_host("a23456789012345"), "A23456789012345");
}

// The DNS host name is the leftmost label of gethostname, asked anew each
// call (no cache), and both names are ASCII host-name characters.
TEST(HostComputerName, FollowsGethostname) {
    char buf[257] = {};
    ASSERT_EQ(::gethostname(buf, 256), 0);
    std::string label(buf);
    label = label.substr(0, label.find('.'));
    const HostComputerName names = host_computer_name();
    if (!label.empty()) {
        EXPECT_EQ(names.dns_host.size(), std::min<std::size_t>(label.size(), kMaxDnsLabelLength));
    } else {
        EXPECT_EQ(names.dns_host, "localhost");
    }
    for (const char c : names.dns_host) {
        EXPECT_TRUE((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-') << names.dns_host;
    }
    EXPECT_EQ(names.netbios, netbios_name_from_dns_host(names.dns_host));
    EXPECT_LE(names.netbios.size(), kMaxComputerNameLength);
}

}  // namespace
}  // namespace vitreo::platform
