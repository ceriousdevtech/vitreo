/// @file icmp_exchange.cpp
/// @brief Echo requests over the host's unprivileged ICMP sockets.

#include "icmp_exchange.hpp"
#include "iphlpapi_internal.hpp"

#include <netinet/icmp6.h>

namespace vitreo::winapi::inline iphlpapi {

namespace {

using Clock = std::chrono::steady_clock;

// ICMPV6_ECHO_REPLY (ipexport.h, packed IPV6_ADDRESS_EX): iphlp_legacy_probe
// reply_sizes, the same on x86 and x64.
constexpr u32 kIcmp6ReplySize = 36;
constexpr u32 kIcmp6AddressOffset = 6;
constexpr u32 kIcmp6ScopeOffset = 22;
constexpr u32 kIcmp6StatusOffset = 28;
constexpr u32 kIcmp6RoundTripOffset = 32;

struct Socket {
    int fd;
    ~Socket() { if (fd >= 0) ::close(fd); }
};

u32 host_error(int error) {
    switch (error) {
    case ENETUNREACH: return kIP_DEST_NET_UNREACHABLE;
    case EHOSTUNREACH: return kIP_DEST_HOST_UNREACHABLE;
    case EMSGSIZE: return kIP_PACKET_TOO_BIG;
    default: return kIP_GENERAL_FAILURE;
    }
}

u16 checksum(const std::vector<u8>& bytes) {
    u32 sum = 0;
    for (usize i = 0; i < bytes.size(); i += 2) {
        sum += static_cast<u32>(bytes[i]) << 8;
        if (i + 1 < bytes.size()) sum += bytes[i + 1];
    }
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return static_cast<u16>(~sum);
}

/// An echo request with an identifier and sequence number of its own: replies
/// to other requests reach this socket too.
std::vector<u8> request_packet(const IcmpEcho& echo) {
    static std::atomic<u32> next_sequence{1};
    const u32 sequence = next_sequence.fetch_add(1);
    std::vector<u8> packet(8 + echo.data.size(), 0);
    packet[0] = echo.six ? ICMP6_ECHO_REQUEST : ICMP_ECHO;
    for (int i = 0; i < 4; ++i) packet[4 + i] = static_cast<u8>(sequence >> (24 - 8 * i));
    std::copy(echo.data.begin(), echo.data.end(), packet.begin() + 8);
    if (!echo.six) {  // the host fills in the ICMPv6 one
        const u16 sum = checksum(packet);
        packet[2] = static_cast<u8>(sum >> 8);
        packet[3] = static_cast<u8>(sum);
    }
    return packet;
}

u32 elapsed_ms(Clock::time_point since) {
    return static_cast<u32>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since).count());
}

/// Wait for a packet. nullopt: there is one. Otherwise the result to return.
std::optional<IcmpResult> wait_for_packet(const IcmpEcho& echo, int fd, int stop_fd,
                                          Clock::time_point deadline, bool first) {
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (!first && left <= 0) return icmp_failure(echo, kIP_REQ_TIMED_OUT);
        pollfd descriptors[2] = {{fd, POLLIN, 0}, {stop_fd, POLLIN, 0}};
        const int ready = ::poll(descriptors, stop_fd >= 0 ? 2 : 1,
                                 static_cast<int>(std::clamp<i64>(left, 0, 0x7fffffff)));
        first = false;
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return icmp_failure(echo, host_error(errno));
        if (ready == 0) return icmp_failure(echo, kIP_REQ_TIMED_OUT);
        if (descriptors[1].revents != 0) return IcmpResult{.aborted = true};
        return std::nullopt;
    }
}

/// The IP_STATUS of an ICMP error message; 0 for other messages, nullopt for a
/// code Windows' value of which is not known.
std::optional<u32> error_status_v4(u8 type, u8 code) {
    switch (type) {
    case ICMP_UNREACH:
        switch (code) {
        case ICMP_UNREACH_NET: return kIP_DEST_NET_UNREACHABLE;
        case ICMP_UNREACH_HOST: return kIP_DEST_HOST_UNREACHABLE;
        case ICMP_UNREACH_PROTOCOL: return kIP_DEST_PROT_UNREACHABLE;
        case ICMP_UNREACH_PORT: return kIP_DEST_PORT_UNREACHABLE;
        case ICMP_UNREACH_NEEDFRAG: return kIP_PACKET_TOO_BIG;
        case ICMP_UNREACH_SRCFAIL: return kIP_BAD_ROUTE;
        default: return std::nullopt;
        }
    case ICMP_TIMXCEED:
        return code == ICMP_TIMXCEED_INTRANS ? kIP_TTL_EXPIRED_TRANSIT : kIP_TTL_EXPIRED_REASSEM;
    case ICMP_PARAMPROB: return kIP_PARAM_PROBLEM;
    case ICMP_SOURCEQUENCH: return kIP_SOURCE_QUENCH;
    default: return 0;
    }
}

/// ipexport.h gives the ICMPv6 errors names of their own for the same values:
/// IP_DEST_NO_ROUTE, IP_DEST_ADDR_UNREACHABLE, IP_DEST_PROHIBITED.
u32 error_status_v6(u8 type, u8 code) {
    switch (type) {
    case ICMP6_DST_UNREACH:
        switch (code) {
        case ICMP6_DST_UNREACH_NOROUTE: return kIP_DEST_NET_UNREACHABLE;
        case ICMP6_DST_UNREACH_ADMIN: return kIP_DEST_PROT_UNREACHABLE;
        case ICMP6_DST_UNREACH_NOPORT: return kIP_DEST_PORT_UNREACHABLE;
        default: return kIP_DEST_HOST_UNREACHABLE;
        }
    case ICMP6_PACKET_TOO_BIG: return kIP_PACKET_TOO_BIG;
    case ICMP6_TIME_EXCEEDED:
        return code == ICMP6_TIME_EXCEED_TRANSIT ? kIP_TTL_EXPIRED_TRANSIT : kIP_TTL_EXPIRED_REASSEM;
    case ICMP6_PARAM_PROB: return kIP_PARAM_PROBLEM;
    default: return 0;
    }
}

/// The ICMP_ECHO_REPLY for the received IPv4 packet.
IcmpResult reply_v4(const IcmpEcho& echo, const u8* packet, usize ip_size, const u8* data,
                    usize data_size, u32 status, u32 round_trip) {
    const u32 header = icmp_reply_header(false, echo.wide);
    const u32 options_at = echo.wide ? kIcmpOptionsOffset64 : kIcmpOptionsOffset32;
    const usize option_size = ip_size - 20;
    if (header + data_size + option_size > echo.reply_size) {
        return icmp_failure(echo, kIP_BUF_TOO_SMALL);
    }
    IcmpResult result{.count = 1, .status = status};
    result.image.assign(header + data_size + option_size, 0);
    u8* const out = result.image.data();
    const auto pointer = [&](usize offset, u64 value) { std::memcpy(out + offset, &value, echo.wide ? 8 : 4); };
    std::memcpy(out, packet + 12, 4);
    std::memcpy(out + 4, &status, 4);
    std::memcpy(out + 8, &round_trip, 4);
    const u16 size16 = static_cast<u16>(data_size);
    std::memcpy(out + 12, &size16, 2);
    pointer(echo.wide ? kIcmpDataOffset64 : kIcmpDataOffset32, echo.reply + header);
    out[options_at] = packet[8];
    out[options_at + 1] = packet[1];
    // Darwin hands raw ICMP sockets ip_off in host byte order (ip(4)).
    u16 fragment = 0;
    std::memcpy(&fragment, packet + 6, sizeof(fragment));
#ifndef __APPLE__
    fragment = ntohs(fragment);
#endif
    out[options_at + 2] = static_cast<u8>((fragment & IP_DF) ? kIP_FLAG_DF : 0);
    out[options_at + 3] = static_cast<u8>(option_size);
    if (option_size) {
        pointer(options_at + (echo.wide ? 8 : 4), echo.reply + header + data_size);
        std::memcpy(out + header + data_size, packet + 20, option_size);
    }
    if (data_size) std::memcpy(out + header, data, data_size);
    return result;
}

IcmpResult exchange_v4(const IcmpEcho& echo, int stop_fd) {
    // Each request owns its socket, so concurrent sends on one handle cannot
    // take one another's replies or change each other's options.
    const Socket socket{::socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP)};
    if (socket.fd < 0) return icmp_failure(echo, host_error(errno));
    const int ttl = echo.ttl;
    const int df = echo.dont_fragment ? 1 : 0;
    sockaddr_in from{};
    from.sin_len = sizeof(from);
    from.sin_family = AF_INET;
    from.sin_addr = echo.from4;
    if (::setsockopt(socket.fd, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl)) != 0 ||
        ::setsockopt(socket.fd, IPPROTO_IP, IP_DONTFRAG, &df, sizeof(df)) != 0 ||
        (!echo.options.empty() &&
         ::setsockopt(socket.fd, IPPROTO_IP, IP_OPTIONS, echo.options.data(),
                      static_cast<socklen_t>(echo.options.size())) != 0) ||
        (echo.from4.s_addr != 0 &&
         ::bind(socket.fd, reinterpret_cast<const sockaddr*>(&from), sizeof(from)) != 0)) {
        return icmp_failure(echo, host_error(errno));
    }
    const std::vector<u8> packet = request_packet(echo);
    sockaddr_in to{};
    to.sin_len = sizeof(to);
    to.sin_family = AF_INET;
    to.sin_addr = echo.to4;
    const auto started = Clock::now();
    if (::sendto(socket.fd, packet.data(), packet.size(), 0,
                 reinterpret_cast<const sockaddr*>(&to), sizeof(to)) < 0) {
        return icmp_failure(echo, host_error(errno));
    }
    const auto deadline = started + std::chrono::milliseconds(echo.timeout_ms);
    std::vector<u8> received(65536);
    for (bool first = true;; first = false) {
        if (auto done = wait_for_packet(echo, socket.fd, stop_fd, deadline, first)) return *done;
        const ssize_t got = ::recv(socket.fd, received.data(), received.size(), 0);
        if (got < 0) return icmp_failure(echo, host_error(errno));
        const usize size = static_cast<usize>(got);
        if (size < 28 || (received[0] >> 4) != 4) continue;
        const usize ip_size = static_cast<usize>(received[0] & 15u) * 4;
        if (ip_size < 20 || ip_size + 8 > size) continue;
        const u8* const icmp = received.data() + ip_size;
        const u8* echoed = icmp;
        usize data_size = size - ip_size - 8;
        std::optional<u32> status = 0;
        if (icmp[0] != ICMP_ECHOREPLY) {
            status = error_status_v4(icmp[0], icmp[1]);
            if (status == 0u) continue;
            // RFC 792 errors quote the triggering IPv4 header and ICMP header.
            if (ip_size + 8 + 20 + 8 > size) continue;
            const usize quoted_ip = static_cast<usize>(icmp[8] & 15u) * 4;
            if (quoted_ip < 20 || ip_size + 8 + quoted_ip + 8 > size) continue;
            echoed = icmp + 8 + quoted_ip;
            data_size = 0;
        }
        if (!std::equal(packet.begin() + 4, packet.begin() + 8, echoed + 4)) continue;
        if (!status) {
            icmp_unsupported("extended ICMP unreachable code translation");
            return icmp_failure(echo, kIP_GENERAL_FAILURE);
        }
        return reply_v4(echo, received.data(), ip_size, icmp + 8, data_size, *status,
                        elapsed_ms(started));
    }
}

IcmpResult exchange_v6(const IcmpEcho& echo, int stop_fd) {
    const Socket socket{::socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6)};
    if (socket.fd < 0) return icmp_failure(echo, host_error(errno));
    const int hops = echo.ttl;
    sockaddr_in6 from{};
    from.sin6_len = sizeof(from);
    from.sin6_family = AF_INET6;
    from.sin6_addr = echo.from6;
    from.sin6_scope_id = echo.from_scope;
    if (::setsockopt(socket.fd, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &hops, sizeof(hops)) != 0 ||
        (!IN6_IS_ADDR_UNSPECIFIED(&echo.from6) &&
         ::bind(socket.fd, reinterpret_cast<const sockaddr*>(&from), sizeof(from)) != 0)) {
        return icmp_failure(echo, host_error(errno));
    }
    const std::vector<u8> packet = request_packet(echo);
    sockaddr_in6 to{};
    to.sin6_len = sizeof(to);
    to.sin6_family = AF_INET6;
    to.sin6_addr = echo.to6;
    to.sin6_scope_id = echo.to_scope;
    const auto started = Clock::now();
    if (::sendto(socket.fd, packet.data(), packet.size(), 0,
                 reinterpret_cast<const sockaddr*>(&to), sizeof(to)) < 0) {
        return icmp_failure(echo, host_error(errno));
    }
    const auto deadline = started + std::chrono::milliseconds(echo.timeout_ms);
    std::vector<u8> received(65536);
    for (bool first = true;; first = false) {
        if (auto done = wait_for_packet(echo, socket.fd, stop_fd, deadline, first)) return *done;
        sockaddr_in6 peer{};
        socklen_t peer_size = sizeof(peer);
        const ssize_t got = ::recvfrom(socket.fd, received.data(), received.size(), 0,
                                       reinterpret_cast<sockaddr*>(&peer), &peer_size);
        if (got < 0) return icmp_failure(echo, host_error(errno));
        const usize size = static_cast<usize>(got);
        if (size < 8) continue;
        if (received[0] != ICMP6_ECHO_REPLY) {
            // RFC 4443 errors quote the IPv6 header and the request.
            const u32 status = error_status_v6(received[0], received[1]);
            constexpr usize kQuoted = 8 + 40;
            if (status == 0 || size < kQuoted + 8 ||
                !std::equal(packet.begin() + 4, packet.begin() + 8, received.begin() + kQuoted + 4)) {
                continue;
            }
            return icmp_failure(echo, status);
        }
        if (!std::equal(packet.begin() + 4, packet.begin() + 8, received.begin() + 4)) continue;
        const usize data_size = size - 8;
        if (kIcmp6ReplySize + data_size > echo.reply_size) {
            return icmp_failure(echo, kIP_BUF_TOO_SMALL);
        }
        IcmpResult result{.count = 1};
        result.image.assign(kIcmp6ReplySize + data_size, 0);
        const u32 round_trip = elapsed_ms(started);
        std::memcpy(result.image.data() + kIcmp6AddressOffset, &peer.sin6_addr, 16);
        std::memcpy(result.image.data() + kIcmp6ScopeOffset, &peer.sin6_scope_id, 4);
        std::memcpy(result.image.data() + kIcmp6RoundTripOffset, &round_trip, 4);
        if (data_size) std::memcpy(result.image.data() + kIcmp6ReplySize, received.data() + 8, data_size);
        return result;
    }
}

} // namespace

u32 icmp_reply_header(bool six, bool wide) {
    return six ? kIcmp6ReplySize : wide ? kIcmpReplySize64 : kIcmpReplySize32;
}

IcmpResult icmp_failure(const IcmpEcho& echo, u32 status) {
    IcmpResult result{.status = status};
    result.image.assign(icmp_reply_header(echo.six, echo.wide), 0);
    std::memcpy(result.image.data() + (echo.six ? kIcmp6StatusOffset : 4), &status, 4);
    return result;
}

void icmp_unsupported(const char* reason) {
    static std::mutex mutex;
    static std::unordered_set<std::string> reported;
    std::lock_guard lock(mutex);
    if (reported.insert(reason).second)
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED iphlpapi!IcmpSendEcho: %s\n", reason);
}

IcmpResult icmp_exchange(const IcmpEcho& echo, int stop_fd) {
    if (echo.reply_size < icmp_reply_header(echo.six, echo.wide) + echo.data.size() ||
        echo.options.size() > 40) {
        return icmp_failure(echo, kIP_GENERAL_FAILURE);  // echo2_no_room, v6_no_room
    }
    return echo.six ? exchange_v6(echo, stop_fd) : exchange_v4(echo, stop_fd);
}

} // namespace vitreo::winapi::iphlpapi
