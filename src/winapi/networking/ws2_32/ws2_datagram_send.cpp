// SPDX-License-Identifier: LGPL-2.1-only

/// @file ws2_datagram_send.cpp
/// @brief The host send behind send, sendto, WSASend, WSASendTo and WSASendMsg

#include "winapi/networking/ws2_32/ws2_32.hpp"
#include "winapi/networking/ws2_32/ws2_32_internal.hpp"

#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

namespace vitreo::winapi::inline ws2_32 {

namespace {

bool same_address(const sockaddr* a, const sockaddr_storage& b) {
    if (a->sa_family != b.ss_family) return false;
    if (a->sa_family == AF_INET) {
        const auto* x = reinterpret_cast<const sockaddr_in*>(a);
        const auto* y = reinterpret_cast<const sockaddr_in*>(&b);
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    const auto* x = reinterpret_cast<const sockaddr_in6*>(a);
    const auto* y = reinterpret_cast<const sockaddr_in6*>(&b);
    return x->sin6_port == y->sin6_port &&
           std::memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr)) == 0;
}

/// A second socket on the local address of @p native_fd, with the options that
/// shape a datagram; -1 with errno.
int open_twin(int native_fd) {
    sockaddr_storage local{};
    socklen_t length = sizeof(local);
    if (::getsockname(native_fd, reinterpret_cast<sockaddr*>(&local), &length) != 0) {
        return -1;
    }
    const int twin = ::socket(local.ss_family, SOCK_DGRAM, 0);
    if (twin < 0) return -1;
    (void)::fcntl(twin, F_SETFD, FD_CLOEXEC);
    ws2_copy_datagram_options(native_fd, twin);
    // Both have to allow it, at the time of the bind.
    int shared = 0;
    socklen_t option_length = sizeof(shared);
    (void)::getsockopt(native_fd, SOL_SOCKET, SO_REUSEPORT, &shared, &option_length);
    const int on = 1;
    (void)::setsockopt(native_fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
    (void)::setsockopt(twin, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
    const int bound = ::bind(twin, reinterpret_cast<const sockaddr*>(&local), length);
    const int error = errno;
    if (shared == 0) {
        (void)::setsockopt(native_fd, SOL_SOCKET, SO_REUSEPORT, &shared, sizeof(shared));
    }
    if (bound == 0) return twin;
    ::close(twin);
    errno = error;
    return -1;
}

/// Send from a connected datagram socket to an address. The datagram goes
/// there, from the socket's own port, and the socket stays connected
/// (ws2_udp_connected_sendto_probe to_other, wsasendto_other,
/// wsasendmsg_other). Darwin refuses an address on a connected socket; giving
/// up the connection for the moment would let datagrams from others in, fail
/// the sends of other threads and lose the address the socket is bound to.
ssize_t send_beside_connection(int native_fd, struct msghdr msg, int native_flags) {
    sockaddr_storage peer{};
    socklen_t length = sizeof(peer);
    const bool connected =
        ::getpeername(native_fd, reinterpret_cast<sockaddr*>(&peer), &length) == 0;
    if (connected && same_address(static_cast<const sockaddr*>(msg.msg_name), peer)) {
        msg.msg_name = nullptr;
        msg.msg_namelen = 0;
        return ::sendmsg(native_fd, &msg, native_flags);
    }
    const int twin = open_twin(native_fd);
    if (twin < 0) return -1;
    const ssize_t sent = ::sendmsg(twin, &msg, native_flags);
    const int error = errno;
    ::close(twin);
    errno = error;
    return sent;
}

/// SO_MAX_MSG_SIZE (ws2_udp_size_probe max_msg_size). Darwin enforces the IPv4
/// limit; a longer IPv6 datagram it accepts and drops.
constexpr usize kMaxDatagram4 = 65507;
constexpr usize kMaxDatagram6 = 65527;

bool too_long(Ws2Manager& mgr, u32 guest_socket, int native_fd, const msghdr& msg) {
    usize bytes = 0;
    for (int i = 0; i < static_cast<int>(msg.msg_iovlen); ++i) bytes += msg.msg_iov[i].iov_len;
    if (bytes <= kMaxDatagram4 || !mgr.datagram_errors().tracked(guest_socket)) return false;
    sockaddr_storage local{};
    socklen_t length = sizeof(local);
    const bool six =
        ::getsockname(native_fd, reinterpret_cast<sockaddr*>(&local), &length) == 0 &&
        local.ss_family == AF_INET6;
    return bytes > (six ? kMaxDatagram6 : kMaxDatagram4);
}

} // namespace

ssize_t ws2_host_send(Ws2Manager& mgr, u32 guest_socket, int native_fd,
                      const struct msghdr& msg, int native_flags) {
    if (too_long(mgr, guest_socket, native_fd, msg)) {
        errno = EMSGSIZE;
        return -1;
    }
    mgr.datagram_errors().before_send(guest_socket);
    for (int attempt = 0;; ++attempt) {
        ssize_t sent = ::sendmsg(native_fd, &msg, native_flags);
        if (sent < 0 && errno == EISCONN && msg.msg_name != nullptr) {
            sent = send_beside_connection(native_fd, msg, native_flags);
        }
        if (sent < 0 && errno == EHOSTUNREACH && attempt == 0) {
            if (ws2_find_multicast_interface(native_fd,
                                             static_cast<const sockaddr*>(msg.msg_name))) {
                continue;
            }
            errno = EHOSTUNREACH;
        }
        if (sent >= 0 || errno != ECONNREFUSED || attempt == 16) return sent;
        // Darwin refuses this send to report an earlier datagram; Winsock
        // reports to receives only (ws2_udp_unreach_probe conn_send_again).
        if (!mgr.datagram_errors().absorb_host_error(guest_socket)) {
            errno = ECONNREFUSED;
            return sent;
        }
    }
}

ssize_t ws2_host_send(Ws2Manager& mgr, u32 guest_socket, int native_fd,
                      const void* data, size_t bytes, int native_flags,
                      const struct sockaddr* to, socklen_t to_len) {
    struct iovec iov {const_cast<void*>(data), bytes};
    struct msghdr msg {};
    msg.msg_name = const_cast<struct sockaddr*>(to);
    msg.msg_namelen = to_len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    return ws2_host_send(mgr, guest_socket, native_fd, msg, native_flags);
}

bool ws2_complete_too_long(Ws2Manager& mgr, u32 error, u32 guest_socket,
                           GuestAddr overlapped, bool is_64bit, GuestAddr routine,
                           u32 issuing_tid) {
    if (error != WSAEMSGSIZE || overlapped == 0) return false;
    mgr.notify_overlapped_completion(static_cast<Handle>(guest_socket), 0, overlapped,
                                     is_64bit, STATUS_DATAGRAM_TOO_LONG, WSAEMSGSIZE,
                                     /*completed_synchronously=*/false, routine,
                                     issuing_tid);
    mgr.set_last_error(WSA_IO_PENDING);
    return true;
}

} // namespace vitreo::winapi::ws2_32
