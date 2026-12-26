// SPDX-License-Identifier: LGPL-2.1-only

/// @file service_socket_io.cpp
/// @brief Ws2Manager::service_socket_io: one reactor pass over the sockets
/// with pending overlapped operations.
///
/// Each kind of operation (receives, sends and ConnectEx, AcceptEx) serves
/// its own queue under m_overlapped_socket_io_mutex; this pass then arms the
/// read and write filters the queues still wait on, and delivers the
/// completions once the lock is released.

#include "ws2_32.hpp"

#include <unordered_set>
#include <utility>

namespace vitreo::winapi::inline ws2_32 {

void Ws2Manager::service_socket_io(std::span<const u32> ready) {
    SocketIoCompletions done;
    {
        std::lock_guard<std::mutex> lock(m_overlapped_socket_io_mutex);
        m_socket_io_dirty.insert(ready.begin(), ready.end());
        const std::unordered_set<u32> dirty = std::exchange(m_socket_io_dirty, {});
        for (const u32 guest_socket : dirty) {
            const int native_fd = get_native_fd(guest_socket);
            const bool recv_read = serve_pending_recvs_locked(guest_socket, native_fd, done);
            const bool accept_read = serve_pending_accepts_locked(guest_socket, native_fd, done);
            const bool write = serve_pending_writes_locked(guest_socket, native_fd, done);
            rearm_socket_io_locked(guest_socket, native_fd, recv_read || accept_read, write, done);
        }
    }
    for (const auto& complete : done) complete();
}

void Ws2Manager::rearm_socket_io_locked(u32 guest_socket, int native_fd,
                                        bool read, bool write,
                                        SocketIoCompletions& done) {
    // A filter armed on a fd the socket no longer owns went away with that
    // fd's close; the number may belong to another socket.
    auto it = m_socket_io_armed.find(guest_socket);
    if (it != m_socket_io_armed.end() && it->second.native_fd != native_fd) {
        m_socket_io_armed.erase(it);
        it = m_socket_io_armed.end();
    }
    if (it == m_socket_io_armed.end()) {
        if (!read && !write) return;
        it = m_socket_io_armed.emplace(guest_socket, ArmedFilters{native_fd}).first;
    }
    ArmedFilters& armed = it->second;
    set_filter_locked(guest_socket, armed, Ws2Reactor::Filter::Read, read, done);
    set_filter_locked(guest_socket, armed, Ws2Reactor::Filter::Write, write, done);
    if (!armed.read && !armed.write) m_socket_io_armed.erase(it);
}

void Ws2Manager::set_filter_locked(u32 guest_socket, ArmedFilters& armed,
                                   Ws2Reactor::Filter filter, bool want,
                                   SocketIoCompletions& done) {
    bool& is_armed = filter == Ws2Reactor::Filter::Read ? armed.read : armed.write;
    if (is_armed == want) return;
    if (!want) {
        m_reactor.disarm(armed.native_fd, filter);
        is_armed = false;
        return;
    }
    const int err = m_reactor.arm(armed.native_fd, filter, guest_socket);
    if (err == 0) {
        is_armed = true;
    } else if (filter == Ws2Reactor::Filter::Read) {
        fail_pending_recvs_locked(guest_socket, err, done);
        fail_pending_accepts_locked(guest_socket, err, done);
    } else {
        fail_pending_writes_locked(guest_socket, err, done);
    }
}

int Ws2Manager::arm_socket_io_read(int native_fd, u32 guest_socket) {
    return m_reactor.arm(native_fd, Ws2Reactor::Filter::Read, guest_socket);
}

void Ws2Manager::disarm_socket_io_read(int native_fd) {
    m_reactor.disarm(native_fd, Ws2Reactor::Filter::Read);
}

} // namespace vitreo::winapi::ws2_32
