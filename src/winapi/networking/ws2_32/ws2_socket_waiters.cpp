// SPDX-License-Identifier: LGPL-2.1-only

/// @file ws2_socket_waiters.cpp
/// @brief See ws2_socket_waiters.hpp.

#include "winapi/networking/ws2_32/ws2_socket_waiters.hpp"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <tuple>
#include <unistd.h>

namespace vitreo::winapi::inline ws2_32 {

namespace {

/// Pipes kept for the next waiting call. More threads than this waiting at
/// once open and close one per call.
constexpr usize kFreePipes = 32;

bool open_pipe(int (&ends)[2]) {
    if (::pipe(ends) != 0) return false;
    for (const int fd : ends) {
        (void)::fcntl(fd, F_SETFL, O_NONBLOCK);
        (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return true;
}

/// Leaves errno alone: a wait ends with the error of what it waited for.
void drain(int fd) {
    const int error = errno;
    char bytes[64];
    while (::read(fd, bytes, sizeof(bytes)) > 0) {
    }
    errno = error;
}

} // namespace

SocketWaiters::Wait::Wait(SocketWaiters& owner, std::span<const u32> sockets)
    : m_owner(owner), m_sockets(sockets) {
    std::lock_guard<std::mutex> lock(owner.m_mutex);
    if (!owner.m_free_pipes.empty()) {
        std::tie(m_read_fd, m_write_fd) = owner.m_free_pipes.back();
        owner.m_free_pipes.pop_back();
    } else if (int ends[2]; open_pipe(ends)) {
        m_read_fd = ends[0];
        m_write_fd = ends[1];
    }
    owner.m_waits.push_back(this);
    // Before the caller looks at its sockets: a change it does not see then
    // happens after this, and wake() finds the count.
    owner.m_waiting.fetch_add(1);
}

SocketWaiters::Wait::~Wait() {
    std::lock_guard<std::mutex> lock(m_owner.m_mutex);
    m_owner.m_waiting.fetch_sub(1);
    std::erase(m_owner.m_waits, this);
    if (m_read_fd < 0) return;
    // No wake can write any more: the pipe is empty after this.
    drain(m_read_fd);
    if (m_owner.m_free_pipes.size() < kFreePipes) {
        m_owner.m_free_pipes.emplace_back(m_read_fd, m_write_fd);
        return;
    }
    ::close(m_read_fd);
    ::close(m_write_fd);
}

void SocketWaiters::Wait::clear() {
    if (m_read_fd >= 0) drain(m_read_fd);
}

SocketWaiters::~SocketWaiters() {
    for (const auto& [read_fd, write_fd] : m_free_pipes) {
        ::close(read_fd);
        ::close(write_fd);
    }
}

void SocketWaiters::wake(u32 socket) {
    if (m_waiting.load() == 0) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const Wait* wait : m_waits) {
        if (wait->m_write_fd < 0) continue;
        if (std::find(wait->m_sockets.begin(), wait->m_sockets.end(), socket) ==
            wait->m_sockets.end()) {
            continue;
        }
        // A full pipe is already readable.
        const char byte = 1;
        (void)!::write(wait->m_write_fd, &byte, 1);
    }
}

} // namespace vitreo::winapi::ws2_32
