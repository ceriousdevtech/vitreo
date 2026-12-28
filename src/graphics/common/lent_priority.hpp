// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <pthread.h>
#include <pthread/qos.h>
#include <sys/qos.h>

#include <algorithm>
#include <atomic>

/// @file lent_priority.hpp
/// @brief A thread of a low scheduling class is raised while a frame waits for
///        what it does.

namespace vitreo::graphics {

/// Work that one thread does and others may come to wait for: a compile. While
/// the cores are busy a compile at a low class takes many times as long, in
/// Metal's compiler service too, which runs it at its caller's class. A
/// condition variable lends the waiting thread's class to nobody, so the
/// waiting thread does it here.
///
/// Every member is called under the mutex that guards the work's own state.
class LentPriority {
public:
    /// The calling thread does the work from now on.
    void begin() noexcept {
        m_thread = ::pthread_self();
        m_class = own_class();
        m_loans = &t_loans;
    }
    /// The calling thread, the one of begin(), is done with it.
    void end() noexcept {
        if (m_override != nullptr) {
            (void)::pthread_override_qos_class_end_np(m_override);
            m_override = nullptr;
            m_loans->fetch_sub(1, std::memory_order_relaxed);
        }
        m_thread = nullptr;
    }
    /// Somebody of class @p wanted waits: the thread runs at least at that
    /// one until end().
    void lend(qos_class_t wanted) noexcept {
        if (m_thread == nullptr || m_override != nullptr || wanted <= m_class) return;
        m_override = ::pthread_override_qos_class_start_np(m_thread, wanted, 0);
        if (m_override != nullptr) m_loans->fetch_add(1, std::memory_order_relaxed);
    }
    /// The class the calling thread runs at, one lent to it included: what it
    /// lends in turn to a thread it waits for.
    [[nodiscard]] static qos_class_t current_class() noexcept {
        return t_loans.load(std::memory_order_relaxed) != 0 ? QOS_CLASS_USER_INTERACTIVE
                                                            : own_class();
    }

private:
    [[nodiscard]] static qos_class_t own_class() noexcept {
        const qos_class_t own = ::qos_class_self();
        return own == QOS_CLASS_UNSPECIFIED ? QOS_CLASS_DEFAULT : own;
    }
    /// Loans the thread has now. Read by itself, written by those who lend.
    static inline thread_local std::atomic<int> t_loans{0};
    pthread_t m_thread{nullptr};
    qos_class_t m_class{QOS_CLASS_UNSPECIFIED};
    std::atomic<int>* m_loans{nullptr};
    pthread_override_t m_override{nullptr};
};

}  // namespace vitreo::graphics
