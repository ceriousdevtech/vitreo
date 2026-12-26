#pragma once
/// @file icmp_exchange.hpp
/// @brief One echo request over the host's ICMP sockets, and the reply buffer
///        Windows writes for it. Holds no guest memory: icmp.cpp copies the
///        request in and the result out, so a request can run on any thread.

#include <vitreo/common.hpp>

#include <vector>

#include <netinet/in.h>

namespace vitreo::winapi::inline iphlpapi {

struct IcmpEcho {
    bool wide = false;          ///< ICMP_ECHO_REPLY has x64 pointers
    GuestAddr reply = 0;        ///< its Data and OptionsData point into this buffer
    u32 reply_size = 0;
    u32 timeout_ms = 0;
    std::vector<u8> data;
    bool has_options = false;   ///< IP_OPTION_INFORMATION was given
    u8 ttl = 128;
    bool dont_fragment = false;
    std::vector<u8> options;    ///< IPv4 header options, padded
    bool six = false;
    in_addr to4{}, from4{};     ///< from: all zero lets the host choose
    in6_addr to6{}, from6{};
    u32 to_scope = 0, from_scope = 0;
};

struct IcmpResult {
    /// Replies in `image`. 0: the request failed with `status`, and `image` is
    /// a reply header that holds it.
    u32 count = 0;
    u32 status = 0;             ///< IP_STATUS
    bool aborted = false;       ///< `stop_fd` became readable: write nothing
    std::vector<u8> image;
};

/// Send @p echo and wait for its reply, its timeout, or @p stop_fd (-1: none).
[[nodiscard]] IcmpResult icmp_exchange(const IcmpEcho& echo, int stop_fd);

/// The result of a request that got no reply.
[[nodiscard]] IcmpResult icmp_failure(const IcmpEcho& echo, u32 status);

/// Bytes of the reply structure without data.
[[nodiscard]] u32 icmp_reply_header(bool six, bool wide);

/// Report a case the host cannot do, once for each reason.
void icmp_unsupported(const char* reason);

} // namespace vitreo::winapi::iphlpapi
