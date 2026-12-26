// SPDX-License-Identifier: LGPL-2.1-only

/// @file ws2_reactor.cpp
/// @brief Ws2Reactor: the kqueue thread behind pending overlapped socket
/// operations.

#include "winapi/networking/ws2_32/ws2_reactor.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

#include <sys/event.h>
#include <unistd.h>

namespace vitreo::winapi::inline ws2_32 {

namespace {

constexpr uintptr_t kKickIdent = 0;
constexpr uintptr_t kStopIdent = 1;

int trigger(int queue, uintptr_t ident) {
    struct kevent change {};
    EV_SET(&change, ident, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    return ::kevent(queue, &change, 1, nullptr, 0, nullptr) == 0 ? 0 : errno;
}

int16_t kqueue_filter(Ws2Reactor::Filter filter) {
    return filter == Ws2Reactor::Filter::Read ? EVFILT_READ : EVFILT_WRITE;
}

} // namespace

Ws2Reactor::Ws2Reactor(WakeFn on_wake) : m_on_wake(std::move(on_wake)) {}

Ws2Reactor::~Ws2Reactor() {
    stop();
}

int Ws2Reactor::kick() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopping) return 0;
    if (m_queue < 0) {
        const int queue = ::kqueue();
        if (queue < 0) return errno;
        struct kevent changes[2]{};
        EV_SET(&changes[0], kKickIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        EV_SET(&changes[1], kStopIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        if (::kevent(queue, changes, 2, nullptr, 0, nullptr) != 0) {
            const int err = errno;
            ::close(queue);
            return err;
        }
        m_queue = queue;
        m_thread = std::thread([this, queue] { run(queue); });
    }
    return trigger(m_queue, kKickIdent);
}

int Ws2Reactor::arm(int native_fd, Filter filter, u32 guest_socket) {
    struct kevent change {};
    EV_SET(&change, static_cast<uintptr_t>(native_fd), kqueue_filter(filter),
           EV_ADD | EV_ENABLE | EV_CLEAR, 0, 0,
           reinterpret_cast<void*>(static_cast<uintptr_t>(guest_socket)));
    return ::kevent(m_queue, &change, 1, nullptr, 0, nullptr) == 0 ? 0 : errno;
}

void Ws2Reactor::disarm(int native_fd, Filter filter) {
    struct kevent change {};
    EV_SET(&change, static_cast<uintptr_t>(native_fd), kqueue_filter(filter), EV_DELETE, 0, 0,
           nullptr);
    (void)::kevent(m_queue, &change, 1, nullptr, 0, nullptr);
}

void Ws2Reactor::stop() {
    std::thread thread;
    int queue = -1;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_queue < 0 || m_stopping) return;
        m_stopping = true;
        queue = m_queue;
        (void)trigger(queue, kStopIdent);
        thread = std::move(m_thread);
    }
    if (thread.joinable()) thread.join();
    std::lock_guard<std::mutex> lock(m_mutex);
    ::close(queue);
    m_queue = -1;
    m_stopping = false;
}

void Ws2Reactor::run(int queue) {
    std::vector<u32> ready;
    for (;;) {
        struct kevent events[64]{};
        const int count = ::kevent(queue, nullptr, 0, events, 64, nullptr);
        if (count < 0) {
            if (errno == EINTR) continue;
            std::fprintf(stderr,
                         "[vitreo] ws2_32 socket reactor: kevent failed errno=%d; "
                         "pending overlapped socket operations no longer complete\n",
                         errno);
            return;
        }
        ready.clear();
        for (int i = 0; i < count; ++i) {
            if (events[i].filter == EVFILT_USER && events[i].ident == kStopIdent) return;
            if (events[i].filter == EVFILT_READ || events[i].filter == EVFILT_WRITE) {
                ready.push_back(static_cast<u32>(reinterpret_cast<uintptr_t>(events[i].udata)));
            }
        }
        m_on_wake(ready);
    }
}

} // namespace vitreo::winapi::ws2_32
