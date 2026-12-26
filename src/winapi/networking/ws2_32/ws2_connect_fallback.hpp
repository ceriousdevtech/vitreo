// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ws2_connect_fallback.hpp
/// @brief Retries an unanswered TCP connection request without TCP options.
///
/// Windows does not ask for TCP timestamps in a connection request ("allowed:
/// Enable on inbound if the peer negotiates. (default)", netsh int tcp set
/// global; Windows 11 oracle: Allowed in every template). macOS always asks,
/// and has no per-socket way to leave out only that option. Some servers for
/// Windows clients drop the request of a macOS host without an answer and take
/// the same one without options. Both systems repeat an unanswered request
/// after one second; from that first repeat on, it goes out without options.
///
/// A server that answers the first request sees no difference.

#include <vitreo/types.hpp>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace vitreo::winapi::inline ws2_32 {

class ConnectFallback {
public:
    /// Call @p use with the host socket of @p guest_socket while it cannot be
    /// closed, or not at all when the guest socket is gone.
    using VisitFn = std::function<void(u32 guest_socket, const std::function<void(int)>& use)>;

    /// macOS repeats an unanswered request after one second. The options are
    /// off before that, and stay for a server that takes up to this long.
    static constexpr std::chrono::milliseconds kPatience{800};
    /// How often a request without options is looked at until it is answered.
    static constexpr std::chrono::milliseconds kLookAgain{100};

    explicit ConnectFallback(VisitFn visit);
    ~ConnectFallback();
    ConnectFallback(const ConnectFallback&) = delete;
    ConnectFallback& operator=(const ConnectFallback&) = delete;

    /// @p guest_socket, a TCP socket, is about to connect. Its outcome need not
    /// be reported: a request that is no longer pending is left alone.
    void watch(u32 guest_socket);
    /// Join the thread. A later watch() starts it again.
    void stop();

private:
    using Clock = std::chrono::steady_clock;
    struct Request {
        u32 guest_socket = 0;
        Clock::time_point look_at;
        bool without_options = false;
    };

    void run();
    /// Look at one request; false when there is nothing left to do for it.
    [[nodiscard]] bool look(Request& request);

    VisitFn m_visit;
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::vector<Request> m_requests;
    std::thread m_thread;
    bool m_stopping = false;
};

} // namespace vitreo::winapi::ws2_32
