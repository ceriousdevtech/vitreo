// SPDX-License-Identifier: LGPL-2.1-only
/// @file graphics_locks.hpp
/// @brief The D3D11 device lock topology: the per-device critical section,
///        the per-context lanes, this thread's holds of them, the lock-rank
///        checker and the `VITREO_D3D11_DEVICE_LOCK` A/B switch.
///
///
///  - DeviceCS: one per device. Exclusive for ID3D11Multithread::Enter
///    (until the matching Leave), shared for device and child methods,
///    DXGI methods of the device's objects, context getters, and every
///    context method while the device is multithread-protected. Readers
///    are counted in per-thread-hashed, cache-line padded slots, so shared
///    acquisitions by many threads do not bounce one cache line; a writer
///    raises its flag and waits for every slot to drain (Dekker order:
///    sequentially consistent increment-then-check / flag-then-scan).
///  - ContextLane: one per context: each call of a protected context is
///    atomic (C9-C11); the immediate context's lane is also what
///    ExecuteCommandList and Present hold for their whole call.
///  - All recursion lives in this thread's hold table, never in the lock:
///    a nested shared request while the thread holds the CS (shared or
///    exclusive) acquires nothing. Enter while holding shared gives the
///    shared hold up, takes exclusive, and the final Leave takes the shared
///    hold back.
///  - suspend_all / resume_all: a blocking wait or a guest callback gives
///    up every CS and lane hold of the thread and takes them back in rank
///    order afterwards (DxgiManager::ApiUnlock).
///
/// Lock order, checked by the rank checker when it is enabled:
///   DeviceCS -> ContextLane -> DXGI lock -> ObjectTable -> leaf locks.
#pragma once

#include <vitreo/common.hpp>

#include <os/lock.h>

#include <array>
#include <atomic>

namespace vitreo::winapi::inline graphics::graphics_locks {

// ---- The A/B switch -------------------------------------------------------

enum class DeviceLockMode : u8 {
    /// DeviceCS / ContextLane / DXGI-only lock (default).
    Split,
    /// VITREO_D3D11_DEVICE_LOCK=global: every D3D11, D3D10 and DXGI entry
    /// takes the one recursive DXGI lock, as before D1d (A/B arm only).
    Global,
};

/// The mode, read once from VITREO_D3D11_DEVICE_LOCK.
[[nodiscard]] DeviceLockMode device_lock_mode() noexcept;
[[nodiscard]] inline bool split_locks() noexcept {
    return device_lock_mode() == DeviceLockMode::Split;
}
/// Tests: switch the mode while no guest entry runs and no lock is held.
void set_device_lock_mode_for_test(DeviceLockMode mode) noexcept;

// ---- Lock ranks -----------------------------------------------------------

enum class Rank : u8 {
    DeviceCS = 1,
    ContextLane = 2,
    Dxgi = 3,
    ObjectTable = 4,
    Leaf = 5,
};
inline constexpr usize kRankCount = 6;

/// On in builds without NDEBUG, or with VITREO_LOCK_RANK_CHECK=1.
[[nodiscard]] bool rank_check_enabled() noexcept;
/// Called on an inversion: the thread holds @p held and acquires @p
/// acquiring of a lower rank. Default: print and abort.
using RankViolationHandler = void (*)(Rank held, Rank acquiring);
/// Tests: force the checker on or off and set the violation handler
/// (nullptr: the default).
void set_rank_check_for_test(bool enabled,
                             RankViolationHandler handler) noexcept;
/// Tests: back to the build / environment default and the default handler.
void reset_rank_check_for_test() noexcept;
/// Bookkeeping of one acquisition / release of a lock of @p rank on this
/// thread. Cheap no-ops while the checker is off.
void rank_acquired(Rank rank) noexcept;
void rank_released(Rank rank) noexcept;

// ---- ReadMostlyLock ---------------------------------------------------------

/// A non-recursive reader/writer lock whose readers touch only their own
/// slot. Writers are mutually exclusive and preferred: a reader that finds
/// a writer flagged backs out and waits.
class ReadMostlyLock {
public:
    ReadMostlyLock() noexcept = default;
    ReadMostlyLock(const ReadMostlyLock&) = delete;
    ReadMostlyLock& operator=(const ReadMostlyLock&) = delete;

    [[nodiscard]] bool try_lock_shared() const noexcept;
    void lock_shared() const noexcept;
    void unlock_shared() const noexcept;
    [[nodiscard]] bool try_lock() const noexcept;
    void lock() const noexcept;
    void unlock() const noexcept;

    /// RAII shared hold.
    class Shared {
    public:
        explicit Shared(const ReadMostlyLock& lock) noexcept : m_lock(lock) {
            m_lock.lock_shared();
        }
        ~Shared() { m_lock.unlock_shared(); }
        Shared(const Shared&) = delete;
        Shared& operator=(const Shared&) = delete;

    private:
        const ReadMostlyLock& m_lock;
    };
    /// RAII exclusive hold.
    class Exclusive {
    public:
        explicit Exclusive(const ReadMostlyLock& lock) noexcept
            : m_lock(lock) {
            m_lock.lock();
        }
        ~Exclusive() { m_lock.unlock(); }
        Exclusive(const Exclusive&) = delete;
        Exclusive& operator=(const Exclusive&) = delete;

    private:
        const ReadMostlyLock& m_lock;
    };

private:
    static constexpr usize kSlots = 16;
    struct alignas(128) Slot {
        mutable std::atomic<u32> readers{0};
    };
    [[nodiscard]] static usize slot_index() noexcept;
    [[nodiscard]] bool enter_shared(const Slot& slot) const noexcept;

    std::array<Slot, kSlots> m_slots{};
    alignas(128) mutable std::atomic<u32> m_writer{0};
    mutable os_unfair_lock m_writers = OS_UNFAIR_LOCK_INIT;
};

/// The device's critical section (physical lock; recursion is per thread,
/// in the hold table).
using DeviceCS = ReadMostlyLock;

/// One context's lane (physical lock; recursion is per thread).
class ContextLane {
public:
    ContextLane() noexcept = default;
    ContextLane(const ContextLane&) = delete;
    ContextLane& operator=(const ContextLane&) = delete;
    [[nodiscard]] bool try_lock() noexcept {
        return os_unfair_lock_trylock(&m_lock);
    }
    void lock() noexcept { os_unfair_lock_lock(&m_lock); }
    void unlock() noexcept { os_unfair_lock_unlock(&m_lock); }

private:
    os_unfair_lock m_lock = OS_UNFAIR_LOCK_INIT;
};

/// A lane from a type-stable pool: lanes are recycled, never freed, so a
/// stale (illegal) caller of a destroyed context waits on a valid lock.
[[nodiscard]] ContextLane* acquire_pooled_lane();
void recycle_pooled_lane(ContextLane* lane) noexcept;

// ---- This thread's holds ----------------------------------------------------

/// Shared hold of @p cs (nothing is acquired when this thread already holds
/// it shared or exclusive).
void cs_acquire_shared(DeviceCS& cs) noexcept;
void cs_release_shared(DeviceCS& cs) noexcept;
/// ID3D11Multithread::Enter: exclusive, recursive; a shared hold of the
/// thread is given up first and comes back at the final release.
void cs_acquire_exclusive(DeviceCS& cs) noexcept;
/// ID3D11Multithread::Leave: false when the thread holds no exclusive hold
/// of @p cs (a Leave without an Enter, a no-op).
[[nodiscard]] bool cs_release_exclusive(DeviceCS& cs) noexcept;
[[nodiscard]] bool cs_held_exclusive(const DeviceCS& cs) noexcept;
[[nodiscard]] u32 cs_shared_depth(const DeviceCS& cs) noexcept;
void lane_acquire(ContextLane& lane) noexcept;
void lane_release(ContextLane& lane) noexcept;
[[nodiscard]] u32 lane_depth(const ContextLane& lane) noexcept;
/// True while this thread holds any CS or lane.
[[nodiscard]] bool thread_holds_any() noexcept;

/// D3D11Manager::PureWorkUnlock: when the thread's only hold is one shared
/// hold of one CS (a device method's own entry), gives it up and returns
/// that CS; nullptr (nothing released) otherwise. A lane or an exclusive
/// hold is never given up here: retaking the CS while holding a lane would
/// invert the order, and an Enter must keep excluding other threads.
[[nodiscard]] DeviceCS* release_sole_shared_hold() noexcept;
void retake_sole_shared_hold(DeviceCS* cs) noexcept;

/// Every CS and lane hold of the thread, given up (ApiUnlock).
class SuspendedHolds {
public:
    struct Hold {
        void* lock{nullptr};
        bool lane{false};
        u32 shared{0};
        u32 exclusive{0};
        u32 lanes{0};
    };
    static constexpr usize kMax = 16;
    std::array<Hold, kMax> holds{};
    usize count{0};
};
[[nodiscard]] SuspendedHolds suspend_all() noexcept;
void resume_all(const SuspendedHolds& holds) noexcept;

/// Graphics guest entries (D3D11 / D3D10 EntryLocks) this thread is
/// inside: the outermost one owns the [d3d11-lock] hold, so a DXGI ApiLock
/// nested in it does not open a hold of its own.
[[nodiscard]] int& thread_entry_depth() noexcept;

/// Tests: this thread's DeviceCS acquisitions (every shared or exclusive
/// request, recursive ones included) since the thread started.
[[nodiscard]] u64 thread_cs_requests() noexcept;
/// Tests: this thread's lane requests.
[[nodiscard]] u64 thread_lane_requests() noexcept;

}  // namespace vitreo::winapi::graphics::graphics_locks
