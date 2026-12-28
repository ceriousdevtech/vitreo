// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_process_sockets.cpp
/// @brief Which processes count as taking part in a network.

#include "platform/process_sockets.hpp"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

using vitreo::platform::has_network_socket;

TEST(ProcessSocketsTest, LocalSocketsAreNoNetwork) {
    int pair[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
    EXPECT_FALSE(has_network_socket(::getpid()));
    ::close(pair[0]);
    ::close(pair[1]);
}

TEST(ProcessSocketsTest, AnyInternetSocketCounts) {
    for (const int family : {AF_INET, AF_INET6}) {
        for (const int type : {SOCK_STREAM, SOCK_DGRAM}) {
            const int fd = ::socket(family, type, 0);
            ASSERT_GE(fd, 0);
            EXPECT_TRUE(has_network_socket(::getpid())) << family << " " << type;
            ::close(fd);
            EXPECT_FALSE(has_network_socket(::getpid()));
        }
    }
}

TEST(ProcessSocketsTest, UnknownProcessesMayHaveSome) {
    EXPECT_TRUE(has_network_socket(-1));
}

} // namespace
