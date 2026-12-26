// SPDX-License-Identifier: LGPL-2.1-only

/// @file ws2_datagram_errors.cpp
/// @brief See ws2_datagram_errors.hpp. ICMP layouts: RFC 792, RFC 4443.

#include "winapi/networking/ws2_32/ws2_datagram_errors.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/icmp6.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>

namespace vitreo::winapi::inline ws2_32 {

namespace {

/// Reports kept per socket. A guest that sends to a dead peer and never
/// receives must not collect them without end.
constexpr usize kMaxReports = 256;

constexpr u8 kIcmp4Unreachable = 3, kIcmp4CodePort = 3;
constexpr u8 kIcmp6Unreachable = 1, kIcmp6CodePort = 4;
constexpr u8 kIpv4MappedPrefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};

int open_icmp(int family, int protocol) {
    const int fd = ::socket(family, SOCK_DGRAM, protocol);
    if (fd < 0) return -1;
    (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    (void)::fcntl(fd, F_SETFL, O_NONBLOCK);
    const int room = 256 * 1024;  // the default holds a handful of messages
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room));
    return fd;
}

void close_if_open(int fd) {
    if (fd >= 0) ::close(fd);
}

void map_v4(u8 (&out)[16], const u8* address) {
    std::memcpy(out, kIpv4MappedPrefix, sizeof(kIpv4MappedPrefix));
    std::memcpy(out + 12, address, 4);
}

struct Endpoint {
    sa_family_t family = AF_UNSPEC;
    u8 address[16] = {};
    u16 port = 0;  // network order
    bool any = false;
};

using NameFn = int (*)(int, sockaddr*, socklen_t*);

/// getsockname / getpeername, IPv4 addresses in their mapped form.
bool read_endpoint(NameFn name, int fd, Endpoint& out) {
    sockaddr_storage ss{};
    socklen_t length = sizeof(ss);
    if (name(fd, reinterpret_cast<sockaddr*>(&ss), &length) != 0) return false;
    out.family = ss.ss_family;
    if (ss.ss_family == AF_INET) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(&ss);
        out.port = in->sin_port;
        out.any = in->sin_addr.s_addr == INADDR_ANY;
        map_v4(out.address, reinterpret_cast<const u8*>(&in->sin_addr));
        return true;
    }
    if (ss.ss_family == AF_INET6) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(&ss);
        out.port = in6->sin6_port;
        out.any = IN6_IS_ADDR_UNSPECIFIED(&in6->sin6_addr);
        std::memcpy(out.address, &in6->sin6_addr, 16);
        return true;
    }
    return false;
}

DatagramErrors::Report report_for(sa_family_t family, const u8 (&address)[16], u16 port,
                                  u32 scope) {
    DatagramErrors::Report out;
    if (family == AF_INET) {
        auto* in = reinterpret_cast<sockaddr_in*>(&out.peer);
        out.peer_len = sizeof(*in);
        in->sin_len = sizeof(*in);
        in->sin_family = AF_INET;
        in->sin_port = port;
        std::memcpy(&in->sin_addr, address + 12, 4);
        return out;
    }
    auto* in6 = reinterpret_cast<sockaddr_in6*>(&out.peer);
    out.peer_len = sizeof(*in6);
    in6->sin6_len = sizeof(*in6);
    in6->sin6_family = AF_INET6;
    in6->sin6_port = port;
    std::memcpy(&in6->sin6_addr, address, 16);
    if (IN6_IS_ADDR_LINKLOCAL(&in6->sin6_addr)) in6->sin6_scope_id = scope;
    return out;
}

bool ipv6_only(int fd) {
    int only = 0;
    socklen_t length = sizeof(only);
    return ::getsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &only, &length) == 0 && only != 0;
}

u32 queued_datagrams(int fd) {
    int count = 0;
    socklen_t length = sizeof(count);
    if (::getsockopt(fd, SOL_SOCKET, SO_NUMRCVPKT, &count, &length) != 0) return 0;
    return static_cast<u32>(std::max(count, 0));
}

} // namespace

void DatagramErrors::track(u32 guest_socket, int native_fd) {
    int type = 0;
    socklen_t length = sizeof(type);
    if (::getsockopt(native_fd, SOL_SOCKET, SO_TYPE, &type, &length) != 0 ||
        type != SOCK_DGRAM) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto [it, added] = m_sources.try_emplace(guest_socket);
    it->second.native_fd = native_fd;
    if (!added) return;
    m_reporting_sockets.fetch_add(1, std::memory_order_relaxed);
    m_received[guest_socket / 64 % m_received.size()].fetch_and(
        ~(u64{1} << (guest_socket % 64)), std::memory_order_relaxed);
}

void DatagramErrors::forget(u32 guest_socket) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_sources.find(guest_socket);
    if (it == m_sources.end()) return;
    if (it->second.reporting) m_reporting_sockets.fetch_sub(1, std::memory_order_relaxed);
    m_pending.fetch_sub(static_cast<u32>(it->second.reports.size()));
    m_sources.erase(it);
}

void DatagramErrors::set_reporting(u32 guest_socket, bool on) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_sources.find(guest_socket);
    if (it == m_sources.end() || it->second.reporting == on) return;
    it->second.reporting = on;
    if (on) m_reporting_sockets.fetch_add(1, std::memory_order_relaxed);
    else m_reporting_sockets.fetch_sub(1, std::memory_order_relaxed);
}

bool DatagramErrors::tracked(u32 guest_socket) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sources.contains(guest_socket);
}

u32 DatagramErrors::pending(u32 guest_socket) const {
    if (m_pending.load(std::memory_order_acquire) == 0) return 0;
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_sources.find(guest_socket);
    return it != m_sources.end() ? static_cast<u32>(it->second.reports.size()) : 0;
}

std::optional<DatagramErrors::Report> DatagramErrors::take(u32 guest_socket, Take which,
                                                           bool peek) {
    if (m_pending.load(std::memory_order_acquire) == 0) return std::nullopt;
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_sources.find(guest_socket);
    if (it == m_sources.end() || it->second.reports.empty()) return std::nullopt;
    Source& source = it->second;
    if (which == Take::NextInLine && source.reports.front().behind > source.received) {
        return std::nullopt;
    }
    const Report report = source.reports.front();
    if (!peek) {
        source.reports.pop_front();
        m_pending.fetch_sub(1);
    }
    return report;
}

void DatagramErrors::count_received(u32 guest_socket) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (const auto it = m_sources.find(guest_socket); it != m_sources.end()) {
        ++it->second.received;
    }
}

void DatagramErrors::queue_locked(Source& source, const Report& report) {
    if (source.reports.size() >= kMaxReports) return;
    // Announced before the queue is measured: a datagram received from here
    // on is counted.
    m_pending.fetch_add(1);
    source.reports.push_back(report);
    source.reports.back().behind = source.received + queued_datagrams(source.native_fd);
}

bool DatagramErrors::absorb_host_error(u32 guest_socket) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_sources.find(guest_socket);
    if (it == m_sources.end()) return false;
    Source& source = it->second;
    // A peek leaves the error on the socket; reading SO_ERROR takes it.
    int error = 0;
    socklen_t length = sizeof(error);
    (void)::getsockopt(source.native_fd, SOL_SOCKET, SO_ERROR, &error, &length);
    if (!m_unavailable || !source.reporting) return true;
    Endpoint peer;
    if (read_endpoint(::getpeername, source.native_fd, peer)) {
        queue_locked(source, report_for(peer.family, peer.address, peer.port, 0));
    }
    return true;
}

void DatagramErrors::start_for(u32 guest_socket) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_thread.joinable() || m_unavailable) return;
    const auto it = m_sources.find(guest_socket);
    if (it == m_sources.end() || !it->second.reporting) return;
    const int icmp4 = open_icmp(AF_INET, IPPROTO_ICMP);
    const int icmp6 = open_icmp(AF_INET6, IPPROTO_ICMPV6);
    if (icmp6 >= 0) {
        // Leave neighbour discovery and the rest of ICMPv6 to the host.
        icmp6_filter only{};
        ICMP6_FILTER_SETBLOCKALL(&only);
        ICMP6_FILTER_SETPASS(ICMP6_DST_UNREACH, &only);
        (void)::setsockopt(icmp6, IPPROTO_ICMPV6, ICMP6_FILTER, &only, sizeof(only));
    }
    int stop[2] = {-1, -1};
    if ((icmp4 < 0 && icmp6 < 0) || ::pipe(stop) != 0) {
        const int error = errno;
        close_if_open(icmp4);
        close_if_open(icmp6);
        m_unavailable = true;
        // before_send has nothing left to do.
        m_listening.store(true, std::memory_order_release);
        std::fprintf(stderr,
                     "[vitreo] ws2_32: no ICMP socket (errno=%d); an unconnected UDP "
                     "socket is not told that a peer's port is unreachable\n",
                     error);
        return;
    }
    for (const int fd : stop) (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    m_stop_fd = stop[1];
    m_thread = std::thread([this, icmp4, icmp6, read_end = stop[0]] {
        run(icmp4, icmp6, read_end);
    });
    m_listening.store(true, std::memory_order_release);
}

void DatagramErrors::stop() {
    std::thread thread;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stop_fd < 0) return;
        ::close(m_stop_fd);
        m_stop_fd = -1;
        thread = std::move(m_thread);
        m_listening.store(false, std::memory_order_release);
    }
    if (thread.joinable()) thread.join();
}

void DatagramErrors::run(int icmp4, int icmp6, int stop_fd) {
    pthread_setname_np("vitreo-udp-errors");
    pollfd wait[3] = {{icmp4, POLLIN, 0}, {icmp6, POLLIN, 0}, {stop_fd, POLLIN, 0}};
    for (;;) {
        if (::poll(wait, 3, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (wait[2].revents != 0) break;
        if (wait[0].revents != 0) hear(icmp4, /*v4=*/true);
        if (wait[1].revents != 0) hear(icmp6, /*v4=*/false);
    }
    close_if_open(icmp4);
    close_if_open(icmp6);
    ::close(stop_fd);
}

void DatagramErrors::hear(int fd, bool v4) {
    u8 message[1500];
    for (;;) {
        sockaddr_storage from{};
        socklen_t from_len = sizeof(from);
        const ssize_t got = ::recvfrom(fd, message, sizeof(message), MSG_DONTWAIT,
                                       reinterpret_cast<sockaddr*>(&from), &from_len);
        if (got < 0) return;
        Quoted quoted;
        const auto length = static_cast<usize>(got);
        if (v4 ? !quote_v4(message, length, quoted) : !quote_v6(message, length, quoted)) {
            continue;
        }
        if (!v4) quoted.scope = reinterpret_cast<const sockaddr_in6*>(&from)->sin6_scope_id;
        deliver(quoted);
    }
}

bool DatagramErrors::quote_v4(const u8* message, usize length, Quoted& out) {
    // The IP header, the ICMP message, then the IP header and the first eight
    // bytes of the datagram it is about.
    if (length < 20) return false;
    const usize outer = (message[0] & 0x0Fu) * 4u;
    if (outer < 20 || length < outer + 8 + 20) return false;
    const u8* icmp = message + outer;
    if (icmp[0] != kIcmp4Unreachable || icmp[1] != kIcmp4CodePort) return false;
    const u8* ip = icmp + 8;
    const usize inner = (ip[0] & 0x0Fu) * 4u;
    if (inner < 20 || length < outer + 8 + inner + 8) return false;
    if (ip[9] != IPPROTO_UDP) return false;
    const u8* udp = ip + inner;
    out.v4 = true;
    map_v4(out.local, ip + 12);
    map_v4(out.remote, ip + 16);
    std::memcpy(&out.local_port, udp, 2);
    std::memcpy(&out.remote_port, udp + 2, 2);
    return true;
}

bool DatagramErrors::quote_v6(const u8* message, usize length, Quoted& out) {
    // The host hands over the ICMPv6 message alone. The quoted datagram starts
    // with its fixed 40-byte header; one with extension headers is not a plain
    // UDP datagram and is left out.
    if (length < 8 + 40 + 8) return false;
    if (message[0] != kIcmp6Unreachable || message[1] != kIcmp6CodePort) return false;
    const u8* ip = message + 8;
    if (ip[6] != IPPROTO_UDP) return false;
    const u8* udp = ip + 40;
    std::memcpy(out.local, ip + 8, 16);
    std::memcpy(out.remote, ip + 24, 16);
    std::memcpy(&out.local_port, udp, 2);
    std::memcpy(&out.remote_port, udp + 2, 2);
    return true;
}

void DatagramErrors::deliver(const Quoted& quoted) {
    u32 chosen = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Sockets can share a port. The one connected to the unreachable peer
        // sent the datagram, else one that is not connected; else one that was
        // connected elsewhere since (conn_reconnect_recv).
        int best = 0;
        Source* source = nullptr;
        sa_family_t family = AF_UNSPEC;
        for (auto& [guest, candidate] : m_sources) {
            Endpoint local;
            if (!read_endpoint(::getsockname, candidate.native_fd, local)) continue;
            if (local.port != quoted.local_port) continue;
            if (local.family == AF_INET && !quoted.v4) continue;
            if (local.family == AF_INET6 && quoted.v4 && ipv6_only(candidate.native_fd)) {
                continue;
            }
            if (!local.any && std::memcmp(local.address, quoted.local, 16) != 0) continue;
            Endpoint peer;
            int rank = 2;
            if (read_endpoint(::getpeername, candidate.native_fd, peer)) {
                rank = peer.port == quoted.remote_port &&
                               std::memcmp(peer.address, quoted.remote, 16) == 0
                           ? 3
                           : 1;
            }
            if (rank <= best) continue;
            best = rank;
            source = &candidate;
            chosen = guest;
            family = local.family;
        }
        if (source == nullptr || !source->reporting) return;
        queue_locked(*source,
                     report_for(family, quoted.remote, quoted.remote_port, quoted.scope));
    }
    m_arrived(chosen);
}

} // namespace vitreo::winapi::ws2_32
