// SPDX-License-Identifier: LGPL-2.1-only

/// @file ws2_connect_fallback.cpp
/// @brief ConnectFallback: the thread that takes the TCP options out of a
/// connection request that got no answer.

#include "winapi/networking/ws2_32/ws2_connect_fallback.hpp"

#include <algorithm>
#include <utility>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netinet/tcp_fsm.h>
#include <sys/socket.h>

namespace vitreo::winapi::inline ws2_32 {

namespace {

[[nodiscard]] bool request_is_pending(int native_fd) {
    tcp_connection_info info{};
    socklen_t length = sizeof(info);
    return ::getsockopt(native_fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &length) == 0 &&
           info.tcpi_state == TCPS_SYN_SENT;
}

[[nodiscard]] bool send_options(int native_fd, bool send) {
    const int leave_out = send ? 0 : 1;
    return ::setsockopt(native_fd, IPPROTO_TCP, TCP_NOOPT, &leave_out, sizeof(leave_out)) == 0;
}

} // namespace

ConnectFallback::ConnectFallback(VisitFn visit) : m_visit(std::move(visit)) {}

ConnectFallback::~ConnectFallback() {
    stop();
}

void ConnectFallback::watch(u32 guest_socket) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopping) return;
    m_requests.push_back({guest_socket, Clock::now() + kPatience, false});
    if (!m_thread.joinable()) {
        m_thread = std::thread([this] { run(); });
    } else if (m_requests.size() == 1) {
        m_changed.notify_one();  // else the thread already wakes before this one is due
    }
}

void ConnectFallback::stop() {
    std::thread thread;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = true;
        thread = std::move(m_thread);
    }
    m_changed.notify_one();
    if (thread.joinable()) thread.join();
    std::lock_guard<std::mutex> lock(m_mutex);
    m_requests.clear();
    m_stopping = false;
}

bool ConnectFallback::look(Request& request) {
    bool keep = false;
    m_visit(request.guest_socket, [&](int native_fd) {
        const bool pending = request_is_pending(native_fd);
        if (pending && !request.without_options) {
            request.without_options = send_options(native_fd, false);
            keep = request.without_options;
        } else if (pending) {
            keep = true;
        } else if (request.without_options) {
            // The answer may still have been to the first request, and then the
            // two sides agreed to use options.
            (void)send_options(native_fd, true);
        }
    });
    return keep;
}

void ConnectFallback::run() {
    std::unique_lock<std::mutex> lock(m_mutex);
    while (!m_stopping) {
        if (m_requests.empty()) {
            m_changed.wait(lock);
            continue;
        }
        const auto next = std::ranges::min_element(m_requests, {}, &Request::look_at);
        if (Clock::now() < next->look_at) {
            const auto due = next->look_at;
            m_changed.wait_until(lock, due);
            continue;
        }
        Request request = *next;
        m_requests.erase(next);
        lock.unlock();  // the visit takes the socket table's lock
        const bool keep = look(request);
        lock.lock();
        if (keep) {
            request.look_at = Clock::now() + kLookAgain;
            m_requests.push_back(request);
        }
    }
}

} // namespace vitreo::winapi::ws2_32
