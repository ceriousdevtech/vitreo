#pragma once

// SPDX-License-Identifier: LGPL-2.1-only

/// @file ws2_reactor.hpp
/// @brief One kqueue and one host thread for every pending overlapped socket
/// operation.

#include <vitreo/common.hpp>

#include <functional>
#include <mutex>
#include <span>
#include <thread>

namespace vitreo::winapi::inline ws2_32 {

/// The process's socket reactor: an EVFILT_READ or EVFILT_WRITE filter per
/// socket with a pending overlapped operation that waits on that direction,
/// and an EVFILT_USER event that makes the thread look again (an operation
/// was queued, cancelled, or completed elsewhere, or the socket closed). The
/// thread starts on the first kick() and is a host thread: it never keeps
/// the guest process alive, and stop() wakes and joins it.
class Ws2Reactor {
public:
    enum class Filter { Read, Write };

    /// Runs on the reactor thread with the guest sockets whose filter fired,
    /// after every wake (also with none, after a kick()).
    using WakeFn = std::function<void(std::span<const u32> ready)>;

    explicit Ws2Reactor(WakeFn on_wake);
    ~Ws2Reactor();
    Ws2Reactor(const Ws2Reactor&) = delete;
    Ws2Reactor& operator=(const Ws2Reactor&) = delete;

    /// Wake the thread, starting it first if needed. Returns 0, or the errno
    /// of a kqueue that could not be created or signalled.
    [[nodiscard]] int kick();
    /// Watch @p native_fd for readiness in one direction (edge-triggered),
    /// reported as @p guest_socket. Reactor thread only. Returns 0 or errno.
    [[nodiscard]] int arm(int native_fd, Filter filter, u32 guest_socket);
    /// Stop watching @p native_fd in one direction. Reactor thread only.
    void disarm(int native_fd, Filter filter);
    /// Wake and join the thread. Must not be called with a lock the wake
    /// function takes. A later kick() starts a new thread.
    void stop();

private:
    void run(int queue);

    WakeFn m_on_wake;
    std::mutex m_mutex;
    int m_queue = -1;
    bool m_stopping = false;
    std::thread m_thread;
};

} // namespace vitreo::winapi::ws2_32
