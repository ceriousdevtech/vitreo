// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file recursive_lock.hpp
/// @brief A recursive mutex whose uncontended path is a few instructions.
#pragma once

#include <atomic>
#include <cstdint>

#include <os/lock.h>
#include <pthread.h>

namespace vitreo {

/// For a lock taken once for every one of the many short calls of an API. A
/// recursive pthread mutex costs several times as much uncontended. A thread
/// that finds it taken sleeps in the kernel until the owner is done, and lends
/// the owner its priority. Meets Lockable; std::unique_lock and
/// std::lock_guard work on it as on std::recursive_mutex.
class RecursiveLock {
public:
    RecursiveLock() = default;
    RecursiveLock(const RecursiveLock&) = delete;
    RecursiveLock& operator=(const RecursiveLock&) = delete;

    void lock() noexcept {
        if (!mine()) {
            os_unfair_lock_lock(&m_lock);
            m_owner.store(pthread_self(), std::memory_order_relaxed);
        }
        ++m_depth;
    }
    [[nodiscard]] bool try_lock() noexcept {
        if (!mine()) {
            if (!os_unfair_lock_trylock(&m_lock)) return false;
            m_owner.store(pthread_self(), std::memory_order_relaxed);
        }
        ++m_depth;
        return true;
    }
    void unlock() noexcept {
        if (--m_depth != 0) return;
        m_owner.store(nullptr, std::memory_order_relaxed);
        os_unfair_lock_unlock(&m_lock);
    }

private:
    /// Only the owner itself can find its own name here.
    [[nodiscard]] bool mine() const noexcept {
        return m_owner.load(std::memory_order_relaxed) == pthread_self();
    }

    os_unfair_lock m_lock = OS_UNFAIR_LOCK_INIT;
    std::uint32_t m_depth{0};  ///< the owner's
    std::atomic<pthread_t> m_owner{nullptr};
};

}  // namespace vitreo
