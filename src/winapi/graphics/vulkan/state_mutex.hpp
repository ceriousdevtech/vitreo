// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file state_mutex.hpp
/// @brief The Vulkan manager's lock, in two parts.
///
/// Every command a program records looks up objects: thousands of calls a
/// frame, from many threads at once. The queue threads change what was
/// submitted several hundred times a frame: fences, semaphores, query results,
/// the states of command buffers. No recorded command reads any of that, but
/// under one lock each of those changes stopped every recording thread.

#include "core/sync/striped_rwlock.hpp"

#include <atomic>

namespace vitreo::winapi::inline vulkan {

/// `objects` guards the tables of the objects commands name (devices, command
/// buffers, memory, buffers, images, views, pipelines and their layouts, render
/// passes, framebuffers, events, query pools), and what has been fixed since
/// one was created or bound. `queue` guards everything else.
///
/// To change what `objects` guards takes both parts, exclusively: lock(). So
/// either part, held in either mode, is enough to read it. A recording thread
/// holds `objects`, shared; the queue threads hold `queue`; the other calls,
/// which may look at both kinds of state, take lock() or lock_shared().
///
/// `queue` comes first: who holds `objects` alone must not ask for it.
///
/// Satisfies the standard requirements of a shared mutex as far as
/// std::unique_lock, std::shared_lock and std::condition_variable_any need
/// them: a wait lets go of both parts.
class StateMutex {
public:
    void lock() noexcept {
        queue.lock();
        objects.lock();
    }
    void unlock() noexcept {
        objects.unlock();
        queue.unlock();
    }
    void lock_shared() noexcept { queue.lock_shared(); }
    void unlock_shared() noexcept { queue.unlock_shared(); }

    StripedRwLock queue;
    StripedRwLock objects;
};

/// A value one thread may read while another changes it, of which the reader
/// needs no more than one of the two.
template <typename Value>
class Relaxed {
public:
    Relaxed(Value value) noexcept : m_value(value) {}
    Relaxed(const Relaxed& other) noexcept : m_value(Value(other)) {}
    Relaxed& operator=(const Relaxed& other) noexcept { return *this = Value(other); }
    Relaxed& operator=(Value value) noexcept {
        m_value.store(value, std::memory_order_relaxed);
        return *this;
    }
    operator Value() const noexcept { return m_value.load(std::memory_order_relaxed); }

private:
    std::atomic<Value> m_value;
};

} // namespace vitreo::winapi::vulkan
