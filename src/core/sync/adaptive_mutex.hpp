// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file adaptive_mutex.hpp
/// @brief A mutex that spins briefly before it parks in the kernel.
#pragma once

#include <mutex>

#include <vitreo/wait_trace.hpp>

namespace vitreo {

/// For locks many threads take for well under a microsecond. A macOS pthread
/// mutex goes to the kernel on the first collision, so the loser sleeps for
/// tens of microseconds over a section that ends in a fraction of one, and
/// every unlock with a sleeper costs the holder a system call. The spin is
/// bounded (about a microsecond): a holder that was preempted is waited for
/// asleep, as before. Meets Lockable; not recursive.
class AdaptiveMutex {
public:
    void lock() {
        if (m_mutex.try_lock()) return;
        for (int round = 0; round < kRounds; ++round) {
            pause();
            if (m_mutex.try_lock()) return;
        }
        diagnostics::wait_trace::Span span(diagnostics::wait_trace::Kind::HostLock,
                                           reinterpret_cast<std::uintptr_t>(this));
        span.ended_by(diagnostics::wait_trace::End::Signalled);
        m_mutex.lock();
    }
    [[nodiscard]] bool try_lock() { return m_mutex.try_lock(); }
    void unlock() { m_mutex.unlock(); }

private:
    static constexpr int kRounds = 24;
    static void pause() noexcept {
        for (int i = 0; i < 4; ++i) {
#if defined(__aarch64__)
            __asm__ __volatile__("isb");
#endif
        }
    }
    std::mutex m_mutex;
};

}  // namespace vitreo
