// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file loader_lock.hpp
/// @brief The process loader lock: recursive, and waitable together with
///        thread-control requests.

#include <vitreo/types.hpp>
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"

#include <condition_variable>
#include <mutex>
#include <thread>
#include <type_traits>

namespace vitreo::winapi::inline ntdll {

/// Windows serializes module mapping, TLS callbacks and every DllMain call
/// under one process-wide recursive lock
/// (https://learn.microsoft.com/en-us/windows/win32/dlls/dllmain). Recursive
/// per host thread, with the BasicLockable/Lockable shape of the
/// std::recursive_mutex it replaces, so std::lock_guard and std::unique_lock
/// keep working. acquire() also gives up when a thread-control request makes
/// its cancel predicate true: ThreadSuspendRegistry wakes the waiters whenever
/// it posts a suspend, terminate or staged-context request.
///
/// Once bind_guest_section() has run, the lock IS the guest critical section
/// PEB->LoaderLock points at (loader_lock_probe: a guest EnterCriticalSection
/// on it blocks another thread's LoadLibrary, and LdrLockLoaderLock shows in
/// its LockCount, RecursionCount and OwningThread). m_depth/m_owner then
/// count only this class's holds; the section's RecursionCount counts those
/// plus the guest's own Enters, so a thread whose guest code holds the
/// section re-enters here.
///
/// Operations on an already-loaded module do not take it: LoadLibrary(Ex)
/// of a loaded DLL in any flag form, GetModuleHandle(Ex), GetProcAddress
/// (forwarders to loaded DLLs included), LdrAddRefDll and a FreeLibrary that
/// is not the last reference complete while another thread holds it
/// (loader_lock_probe{32,64}). ModuleManager runs those under its table lock
/// alone and falls back to this lock when the module is still loading or is
/// being unloaded.
///
/// Lock order: ThreadSuspendRegistry's listener lock -> m_mu -> the
/// section's CriticalSectionManager locks. m_mu is never held while waiting.
/// Held as a whole, this lock comes before ModuleManager::m_tables_mutex.
class LoaderLock final : private ThreadSuspendRegistry::ControlListener {
public:
    LoaderLock();
    ~LoaderLock();
    LoaderLock(const LoaderLock&) = delete;
    LoaderLock& operator=(const LoaderLock&) = delete;

    void lock();
    void unlock();
    [[nodiscard]] bool try_lock();
    [[nodiscard]] bool held_by_current_thread();

    /// Takes the lock, or returns false without it once @p cancel() is true.
    /// @p cancel runs with an internal mutex held, so it must neither block
    /// nor take a lock. It is checked before the lock is taken: a pending
    /// request wins over a free lock.
    template <typename Cancel>
    [[nodiscard]] bool acquire(Cancel&& cancel) {
        const auto self = std::this_thread::get_id();
        std::unique_lock<std::mutex> lk(m_mu);
        if (m_section != nullptr) {
            lk.unlock();
            using Fn = std::remove_reference_t<Cancel>;
            return acquire_section(CriticalSectionManager::HostCancel{
                [](void* c) { return static_cast<bool>((*static_cast<Fn*>(c))()); },
                const_cast<void*>(static_cast<const void*>(&cancel))});
        }
        for (;;) {
            if (cancel()) return false;
            if (m_depth == 0 || m_owner == self) break;
            ++m_waiters;
            m_cv.wait(lk);
            --m_waiters;
        }
        m_owner = self;
        ++m_depth;
        return true;
    }

    /// Makes every acquire() waiter re-check its cancel predicate.
    void wake_waiters();

    /// Makes the guest critical section at @p cs_addr (PEB->LoaderLock) this
    /// lock's representation from now on. @p sections must outlive the lock.
    /// Call while no thread holds or waits for the lock. False, with a
    /// diagnostic, when the section cannot be host-owned (the lock then
    /// stays apart from it).
    bool bind_guest_section(CriticalSectionManager& sections, GuestAddr cs_addr);

private:
    void thread_control_requested() noexcept override { wake_waiters(); }

    bool acquire_section(CriticalSectionManager::HostCancel cancel);
    /// A hold the calling thread already has: one of this class's, or the
    /// guest's own Enter of the section. Caller holds m_mu.
    bool reenter_section_locked(std::thread::id self, u32 tid);

    std::mutex m_mu;
    std::condition_variable m_cv;
    std::thread::id m_owner;
    u32 m_depth = 0;
    u32 m_waiters = 0;
    CriticalSectionManager* m_section = nullptr;
    GuestAddr m_section_addr = 0;
};

}  // namespace vitreo::winapi::ntdll
