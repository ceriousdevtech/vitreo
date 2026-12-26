// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ws2_socket_waiters.hpp
/// @brief Wakes the threads that wait on a socket for a reason poll() misses.
///
/// select and WSAPoll wait in the host's poll(). Winsock ends such a wait for
/// events the host descriptor never shows: closesocket on another thread
/// (ws2_poll_probe closed_while_waiting; Darwin drops a closed descriptor from
/// a running poll without waking it). A waiting call names its sockets here
/// and adds fd() to its poll set; whoever changes such a state calls wake().

#include <vitreo/types.hpp>

#include <atomic>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline ws2_32 {

class SocketWaiters {
public:
    /// One waiting call. The sockets are borrowed: the caller keeps them alive
    /// until the Wait ends. Look at the sockets' state after constructing it;
    /// a change made from then on makes fd() readable.
    class Wait {
    public:
        Wait(SocketWaiters& owner, std::span<const u32> sockets);
        ~Wait();
        Wait(const Wait&) = delete;
        Wait& operator=(const Wait&) = delete;

        /// Readable after a wake. -1 when the host is out of descriptors: the
        /// caller then has to look again in short steps (kNoPipeStepMs).
        [[nodiscard]] int fd() const { return m_read_fd; }
        /// Take the wake, before looking at the sockets again.
        void clear();

    private:
        friend class SocketWaiters;
        SocketWaiters& m_owner;
        std::span<const u32> m_sockets;
        int m_read_fd = -1;
        int m_write_fd = -1;
    };

    static constexpr int kNoPipeStepMs = 50;

    SocketWaiters() = default;
    ~SocketWaiters();
    SocketWaiters(const SocketWaiters&) = delete;
    SocketWaiters& operator=(const SocketWaiters&) = delete;

    /// Wake every call that waits on @p socket. Costs one load when no call
    /// waits. Change the state first, then call this.
    void wake(u32 socket);

private:
    std::atomic<u32> m_waiting{0};
    std::mutex m_mutex;
    std::vector<Wait*> m_waits;
    std::vector<std::pair<int, int>> m_free_pipes;  // read end, write end
};

} // namespace vitreo::winapi::ws2_32
