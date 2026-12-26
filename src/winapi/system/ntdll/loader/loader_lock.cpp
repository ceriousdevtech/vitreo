// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#include "winapi/system/ntdll/loader/loader_lock.hpp"

#include "winapi/system/ntdll/thread/thread.hpp"

#include <cstdio>
#include <cstdlib>

namespace vitreo::winapi::inline ntdll {

LoaderLock::LoaderLock() {
    ThreadSuspendRegistry::instance().add_control_listener(this);
}

LoaderLock::~LoaderLock() {
    ThreadSuspendRegistry::instance().remove_control_listener(this);
}

void LoaderLock::lock() {
    (void)acquire([] { return false; });
}

bool LoaderLock::try_lock() {
    const auto self = std::this_thread::get_id();
    std::lock_guard<std::mutex> lk(m_mu);
    if (m_section != nullptr) {
        const u32 tid = ThreadManager::get_current_thread_id_static();
        if (reenter_section_locked(self, tid)) return true;
        if (!m_section->host_try_lock(m_section_addr)) return false;
        m_section->host_set_owner(m_section_addr, tid);
        m_owner = self;
        m_depth = 1;
        return true;
    }
    if (m_depth != 0 && m_owner != self) return false;
    m_owner = self;
    ++m_depth;
    return true;
}

bool LoaderLock::held_by_current_thread() {
    std::lock_guard<std::mutex> lk(m_mu);
    return m_depth != 0 && m_owner == std::this_thread::get_id();
}

void LoaderLock::unlock() {
    std::lock_guard<std::mutex> lk(m_mu);
    if (m_depth == 0 || m_owner != std::this_thread::get_id()) {
        std::fprintf(stderr, "[loader] loader lock released by a non-owner\n");
        std::abort();
    }
    if (--m_depth == 0) m_owner = std::thread::id{};
    if (m_section != nullptr) {
        // Guest code may have left the section under this hold (an
        // unbalanced LeaveCriticalSection); releasing again would free a
        // section another thread may own by now.
        const u32 tid = ThreadManager::get_current_thread_id_static();
        if (m_section->recursion_count(m_section_addr) == 0 ||
            m_section->owning_thread(m_section_addr) != tid) {
            std::fprintf(stderr,
                         "[loader] PEB->LoaderLock was released by guest code "
                         "under a loader hold; not released again\n");
            return;
        }
        m_section->leave(m_section_addr);
        return;
    }
    if (m_depth != 0) return;
    // notify_all, not notify_one: a woken acquire() can leave through its
    // cancel predicate without taking the lock.
    if (m_waiters != 0) m_cv.notify_all();
}

void LoaderLock::wake_waiters() {
    CriticalSectionManager* section = nullptr;
    GuestAddr section_addr = 0;
    {
        // Taking m_mu orders the caller's request store before a waiter's
        // next predicate check, so a waiter between its check and its wait
        // still wakes.
        std::lock_guard<std::mutex> lk(m_mu);
        if (m_waiters != 0) m_cv.notify_all();
        section = m_section;
        section_addr = m_section_addr;
    }
    if (section != nullptr) section->host_wake(section_addr);
}

bool LoaderLock::bind_guest_section(CriticalSectionManager& sections,
                                    GuestAddr cs_addr) {
    std::lock_guard<std::mutex> lk(m_mu);
    if (m_depth != 0 || m_waiters != 0 || cs_addr == 0 ||
        !sections.host_lockable(cs_addr)) {
        std::fprintf(stderr,
                     "[vitreo] UNIMPLEMENTED ntdll!PEB->LoaderLock: section "
                     "0x%llx kept apart from the loader lock (%s)\n",
                     static_cast<unsigned long long>(cs_addr),
                     m_depth != 0 || m_waiters != 0
                         ? "loader lock in use"
                         : "no accelerated critical-section backing");
        return false;
    }
    m_section = &sections;
    m_section_addr = cs_addr;
    return true;
}

bool LoaderLock::reenter_section_locked(std::thread::id self, u32 tid) {
    if (m_depth != 0 && m_owner == self) {
        m_section->host_add_recursion(m_section_addr);
        ++m_depth;
        return true;
    }
    // Only guest code takes the section without m_depth: an owner equal to
    // this thread's guest id is this thread's own Enter. Threads with no
    // guest id (0) never match.
    if (m_depth == 0 && tid != 0 &&
        m_section->owning_thread(m_section_addr) == tid &&
        m_section->recursion_count(m_section_addr) != 0) {
        m_section->host_add_recursion(m_section_addr);
        m_owner = self;
        m_depth = 1;
        return true;
    }
    return false;
}

bool LoaderLock::acquire_section(CriticalSectionManager::HostCancel cancel) {
    const auto self = std::this_thread::get_id();
    const u32 tid = ThreadManager::get_current_thread_id_static();
    {
        std::lock_guard<std::mutex> lk(m_mu);
        if (cancel()) return false;
        if (reenter_section_locked(self, tid)) return true;
    }
    if (!m_section->host_lock(m_section_addr, cancel)) return false;
    // Ownership is recorded under m_mu, together with m_depth, so that
    // reenter_section_locked never mistakes this hold for a guest Enter of
    // a thread with the same guest id.
    std::lock_guard<std::mutex> lk(m_mu);
    m_section->host_set_owner(m_section_addr, tid);
    m_owner = self;
    m_depth = 1;
    return true;
}

}  // namespace vitreo::winapi::ntdll
