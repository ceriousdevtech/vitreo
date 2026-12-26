// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ws2_datagram_errors.hpp
/// @brief Tells a UDP socket that a datagram it sent found no one.
///
/// When a datagram meets a closed port, the other end answers with an ICMP
/// port unreachable. Winsock puts that answer into the sender's receive queue,
/// in order with the datagrams, and the next receive fails with
/// WSAECONNRESET and the address that was unreachable. SIO_UDP_CONNRESET
/// turns it off (Learn, recvfrom and Winsock IOCTLs;
/// tools/oracle_probe/ws2_udp_unreach_probe).
///
/// Darwin reports it to connected sockets only, one at a time and out of order
/// with data. Its unprivileged ICMP datagram sockets do receive the message,
/// with the head of the datagram that caused it, so DatagramErrors listens
/// there and keeps one queue of reports per guest socket. The listener starts
/// with the first datagram that a socket with reporting on sends.

#include <vitreo/types.hpp>

#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

#include <sys/socket.h>

namespace vitreo::winapi::inline ws2_32 {

class DatagramErrors {
public:
    /// The address a datagram could not be delivered to.
    struct Report {
        sockaddr_storage peer{};
        socklen_t peer_len = 0;
        u64 behind = 0;  ///< delivered once this many datagrams were received
    };
    /// Called without a lock, on the listener's thread, after a report was
    /// queued for a guest socket.
    using ArrivedFn = std::function<void(u32 guest_socket)>;

    explicit DatagramErrors(ArrivedFn arrived) : m_arrived(std::move(arrived)) {}
    ~DatagramErrors() { stop(); }
    DatagramErrors(const DatagramErrors&) = delete;
    DatagramErrors& operator=(const DatagramErrors&) = delete;

    /// @p guest_socket now stands for @p native_fd. Ignores all but datagram
    /// sockets.
    void track(u32 guest_socket, int native_fd);
    /// Call before the host descriptor is closed.
    void forget(u32 guest_socket);
    /// SIO_UDP_CONNRESET. Reports already queued stay (reset_off_pending).
    void set_reporting(u32 guest_socket, bool on);

    /// Before a datagram leaves: from now on the answer to it must be heard.
    void before_send(u32 guest_socket) {
        if (m_listening.load(std::memory_order_acquire) ||
            m_reporting_sockets.load(std::memory_order_relaxed) == 0) {
            return;
        }
        start_for(guest_socket);
    }
    /// The host refused a send or receive with ECONNREFUSED: its own, single
    /// report on a connected socket. True when the caller has to repeat the
    /// call -- the listener delivers the report, or, where there is no
    /// listener, it was queued here. False for a socket that is not a
    /// datagram socket.
    [[nodiscard]] bool absorb_host_error(u32 guest_socket);

    /// Reports that wait, next in line or behind datagrams.
    [[nodiscard]] u32 pending(u32 guest_socket) const;
    enum class Take { NextInLine, First };
    /// Take the oldest report: only if no datagram is in front of it, or
    /// (First) in any case, when the caller found no datagram after all.
    [[nodiscard]] std::optional<Report> take(u32 guest_socket, Take which, bool peek);
    /// A datagram was received (not peeked at).
    void datagram_received(u32 guest_socket) {
        std::atomic<u64>& word = m_received[guest_socket / 64 % m_received.size()];
        const u64 bit = u64{1} << (guest_socket % 64);
        if ((word.load(std::memory_order_relaxed) & bit) == 0) {
            word.fetch_or(bit, std::memory_order_relaxed);
        }
        if (m_pending.load(std::memory_order_acquire) != 0) count_received(guest_socket);
    }
    /// Whether the socket ever received a datagram.
    [[nodiscard]] bool any_received(u32 guest_socket) const {
        return (m_received[guest_socket / 64 % m_received.size()].load(
                    std::memory_order_relaxed) >> (guest_socket % 64) & 1) != 0;
    }
    [[nodiscard]] bool tracked(u32 guest_socket) const;

    void stop();

private:
    struct Source {
        int native_fd = -1;
        bool reporting = true;  // the Windows default (reset_on, conn_recv_1)
        u64 received = 0;       // counted while any report waits
        std::deque<Report> reports;
    };
    /// The local and remote end of the datagram an ICMP message quotes, IPv4
    /// addresses in their mapped form.
    struct Quoted {
        bool v4 = false;
        u8 local[16] = {};
        u8 remote[16] = {};
        u16 local_port = 0;   // network order
        u16 remote_port = 0;  // network order
        u32 scope = 0;
    };

    void start_for(u32 guest_socket);
    void run(int icmp4, int icmp6, int stop_fd);
    void hear(int fd, bool v4);
    [[nodiscard]] static bool quote_v4(const u8* message, usize length, Quoted& out);
    [[nodiscard]] static bool quote_v6(const u8* message, usize length, Quoted& out);
    void deliver(const Quoted& quoted);
    void queue_locked(Source& source, const Report& report);
    void count_received(u32 guest_socket);

    ArrivedFn m_arrived;
    std::atomic<bool> m_listening{false};
    std::atomic<u32> m_reporting_sockets{0};
    std::atomic<u32> m_pending{0};  // reports waiting on all sockets
    // One bit for each guest socket, by its number; two that are 4096 apart
    // share one.
    std::array<std::atomic<u64>, 64> m_received{};

    mutable std::mutex m_mutex;
    std::unordered_map<u32, Source> m_sources;
    bool m_unavailable = false;  // no ICMP socket: only the host's own reports
    int m_stop_fd = -1;          // write end; closing it ends the listener
    std::thread m_thread;
};

} // namespace vitreo::winapi::ws2_32
