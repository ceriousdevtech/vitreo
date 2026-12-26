// SPDX-License-Identifier: LGPL-2.1-only
/// @file graphics_locks.cpp
/// @brief The D3D11 device lock topology (graphics_locks.hpp).

#include "winapi/graphics/common/graphics_locks.hpp"

#include "winapi/graphics/common/device_lock_profile.hpp"
#include "winapi/graphics/common/winapi_graphics_common_switches.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace vitreo::winapi::inline graphics::graphics_locks {

// ---- Mode -------------------------------------------------------------------

namespace {

std::atomic<u8> g_mode_override{0xFF};

[[nodiscard]] DeviceLockMode mode_from_env() noexcept {
    const char* value =
        switches::winapi_graphics_common::d3d11_device_lock.c_str();
    if (value != nullptr && std::strcmp(value, "global") == 0) {
        std::fprintf(stderr,
                     "[d3d11-lock] VITREO_D3D11_DEVICE_LOCK=global: one "
                     "device lock for every graphics entry (A/B arm)\n");
        return DeviceLockMode::Global;
    }
    return DeviceLockMode::Split;
}

}  // namespace

DeviceLockMode device_lock_mode() noexcept {
    static const DeviceLockMode from_env = mode_from_env();
    const u8 forced = g_mode_override.load(std::memory_order_relaxed);
    return forced == 0xFF ? from_env : static_cast<DeviceLockMode>(forced);
}

void set_device_lock_mode_for_test(DeviceLockMode mode) noexcept {
    g_mode_override.store(static_cast<u8>(mode), std::memory_order_relaxed);
}

// ---- Ranks ------------------------------------------------------------------

namespace {

std::atomic<int> g_rank_forced{-1};
std::atomic<RankViolationHandler> g_rank_handler{nullptr};
thread_local std::array<u32, kRankCount> t_ranks{};

[[nodiscard]] bool rank_check_default() noexcept {
#ifndef NDEBUG
    return true;
#else
    return switches::winapi_graphics_common::lock_rank_check.read_now();
#endif
}

[[nodiscard]] const char* rank_name(Rank rank) noexcept {
    switch (rank) {
    case Rank::DeviceCS: return "DeviceCS";
    case Rank::ContextLane: return "ContextLane";
    case Rank::Dxgi: return "DXGI";
    case Rank::ObjectTable: return "ObjectTable";
    case Rank::Leaf: return "leaf";
    }
    return "?";
}

}  // namespace

bool rank_check_enabled() noexcept {
    static const bool from_env = rank_check_default();
    const int forced = g_rank_forced.load(std::memory_order_relaxed);
    return forced < 0 ? from_env : forced != 0;
}

void set_rank_check_for_test(bool enabled,
                             RankViolationHandler handler) noexcept {
    g_rank_handler.store(handler, std::memory_order_relaxed);
    g_rank_forced.store(enabled ? 1 : 0, std::memory_order_relaxed);
}

void reset_rank_check_for_test() noexcept {
    g_rank_handler.store(nullptr, std::memory_order_relaxed);
    g_rank_forced.store(-1, std::memory_order_relaxed);
}

void rank_acquired(Rank rank) noexcept {
    if (!rank_check_enabled()) return;
    const usize index = static_cast<usize>(rank);
    // Same rank is allowed (a second lane, a second leaf table); only a
    // strictly higher held rank is an inversion.
    for (usize higher = index + 1; higher < kRankCount; ++higher) {
        if (t_ranks[higher] == 0) continue;
        if (RankViolationHandler handler =
                g_rank_handler.load(std::memory_order_relaxed)) {
            handler(static_cast<Rank>(higher), rank);
        } else {
            std::fprintf(stderr,
                         "[d3d11-lock] lock order violated: acquiring %s "
                         "while holding %s\n",
                         rank_name(rank), rank_name(static_cast<Rank>(higher)));
            std::abort();
        }
        break;
    }
    ++t_ranks[index];
}

void rank_released(Rank rank) noexcept {
    if (!rank_check_enabled()) return;
    u32& count = t_ranks[static_cast<usize>(rank)];
    if (count != 0) --count;
}

// ---- ReadMostlyLock ---------------------------------------------------------

usize ReadMostlyLock::slot_index() noexcept {
    static std::atomic<usize> next{0};
    thread_local const usize index =
        next.fetch_add(1, std::memory_order_relaxed) % kSlots;
    return index;
}

bool ReadMostlyLock::enter_shared(const Slot& slot) const noexcept {
    slot.readers.fetch_add(1, std::memory_order_seq_cst);
    if (m_writer.load(std::memory_order_seq_cst) == 0) return true;
    // A writer is flagged: back out, and wake it if it waits for this slot.
    slot.readers.fetch_sub(1, std::memory_order_seq_cst);
    slot.readers.notify_all();
    return false;
}

bool ReadMostlyLock::try_lock_shared() const noexcept {
    return enter_shared(m_slots[slot_index()]);
}

void ReadMostlyLock::lock_shared() const noexcept {
    const Slot& slot = m_slots[slot_index()];
    while (!enter_shared(slot)) {
        m_writer.wait(1, std::memory_order_seq_cst);
    }
}

void ReadMostlyLock::unlock_shared() const noexcept {
    const Slot& slot = m_slots[slot_index()];
    slot.readers.fetch_sub(1, std::memory_order_seq_cst);
    if (m_writer.load(std::memory_order_seq_cst) != 0) slot.readers.notify_all();
}

bool ReadMostlyLock::try_lock() const noexcept {
    if (!os_unfair_lock_trylock(&m_writers)) return false;
    m_writer.store(1, std::memory_order_seq_cst);
    for (const Slot& slot : m_slots) {
        if (slot.readers.load(std::memory_order_seq_cst) != 0) {
            m_writer.store(0, std::memory_order_seq_cst);
            m_writer.notify_all();
            os_unfair_lock_unlock(&m_writers);
            return false;
        }
    }
    return true;
}

void ReadMostlyLock::lock() const noexcept {
    os_unfair_lock_lock(&m_writers);
    m_writer.store(1, std::memory_order_seq_cst);
    for (const Slot& slot : m_slots) {
        for (u32 seen = slot.readers.load(std::memory_order_seq_cst);
             seen != 0;
             seen = slot.readers.load(std::memory_order_seq_cst)) {
            slot.readers.wait(seen, std::memory_order_seq_cst);
        }
    }
}

void ReadMostlyLock::unlock() const noexcept {
    m_writer.store(0, std::memory_order_seq_cst);
    m_writer.notify_all();
    os_unfair_lock_unlock(&m_writers);
}

// ---- Lane pool --------------------------------------------------------------

namespace {

struct LanePool {
    std::mutex mu;
    std::vector<ContextLane*> free;
};

LanePool& lane_pool() {
    static auto* pool = new LanePool();  // never destroyed: lanes outlive
    return *pool;                        // every static destructor
}

}  // namespace

ContextLane* acquire_pooled_lane() {
    LanePool& pool = lane_pool();
    {
        std::lock_guard lock(pool.mu);
        if (!pool.free.empty()) {
            ContextLane* lane = pool.free.back();
            pool.free.pop_back();
            return lane;
        }
    }
    return new ContextLane();
}

void recycle_pooled_lane(ContextLane* lane) noexcept {
    if (lane == nullptr) return;
    LanePool& pool = lane_pool();
    std::lock_guard lock(pool.mu);
    pool.free.push_back(lane);
}

// ---- Thread holds -----------------------------------------------------------

namespace {

using Hold = SuspendedHolds::Hold;

struct ThreadHolds {
    std::array<Hold, SuspendedHolds::kMax> holds{};
    usize count{0};
    u64 cs_requests{0};
    u64 lane_requests{0};

    Hold* find(const void* lock) noexcept {
        for (usize i = 0; i < count; ++i) {
            if (holds[i].lock == lock) return &holds[i];
        }
        return nullptr;
    }
    Hold& get(void* lock, bool lane) noexcept {
        if (Hold* hold = find(lock)) return *hold;
        if (count == holds.size()) {
            std::fprintf(stderr,
                         "[d3d11-lock] more than %zu device locks held by one "
                         "thread\n",
                         holds.size());
            std::abort();
        }
        holds[count] = Hold{lock, lane, 0, 0, 0};
        return holds[count++];
    }
    void drop_if_empty(Hold& hold) noexcept {
        if (hold.shared != 0 || hold.exclusive != 0 || hold.lanes != 0) return;
        const usize index = static_cast<usize>(&hold - holds.data());
        holds[index] = holds[count - 1];
        --count;
    }
};

thread_local ThreadHolds t_holds;

/// Physical acquisitions, counted by the meter when contended.
void physical_shared(DeviceCS& cs) noexcept {
    if (!cs.try_lock_shared()) {
        const u64 start = device_lock_profile::wait_started();
        cs.lock_shared();
        device_lock_profile::wait_finished(start);
    }
    rank_acquired(Rank::DeviceCS);
}
void physical_unshared(DeviceCS& cs) noexcept {
    rank_released(Rank::DeviceCS);
    cs.unlock_shared();
}
void physical_exclusive(DeviceCS& cs) noexcept {
    if (!cs.try_lock()) {
        const u64 start = device_lock_profile::wait_started();
        cs.lock();
        device_lock_profile::wait_finished(start);
    }
    rank_acquired(Rank::DeviceCS);
}
void physical_unexclusive(DeviceCS& cs) noexcept {
    rank_released(Rank::DeviceCS);
    cs.unlock();
}
void physical_lane(ContextLane& lane) noexcept {
    if (!lane.try_lock()) {
        const u64 start = device_lock_profile::wait_started();
        lane.lock();
        device_lock_profile::wait_finished(start);
    }
    rank_acquired(Rank::ContextLane);
}
void physical_unlane(ContextLane& lane) noexcept {
    rank_released(Rank::ContextLane);
    lane.unlock();
}

}  // namespace

void cs_acquire_shared(DeviceCS& cs) noexcept {
    ++t_holds.cs_requests;
    Hold& hold = t_holds.get(&cs, false);
    if (hold.shared++ == 0 && hold.exclusive == 0) physical_shared(cs);
}

void cs_release_shared(DeviceCS& cs) noexcept {
    Hold* hold = t_holds.find(&cs);
    if (hold == nullptr || hold->shared == 0) return;
    if (--hold->shared == 0 && hold->exclusive == 0) physical_unshared(cs);
    t_holds.drop_if_empty(*hold);
}

void cs_acquire_exclusive(DeviceCS& cs) noexcept {
    ++t_holds.cs_requests;
    Hold& hold = t_holds.get(&cs, false);
    if (hold.exclusive++ != 0) return;
    // Upgrade: give the shared hold up first (a waiting writer would
    // otherwise wait for this thread's own reader count).
    if (hold.shared != 0) physical_unshared(cs);
    physical_exclusive(cs);
}

bool cs_release_exclusive(DeviceCS& cs) noexcept {
    Hold* hold = t_holds.find(&cs);
    if (hold == nullptr || hold->exclusive == 0) return false;
    if (--hold->exclusive == 0) {
        physical_unexclusive(cs);
        // The shared depth an entry still counts comes back.
        if (hold->shared != 0) physical_shared(cs);
    }
    t_holds.drop_if_empty(*hold);
    return true;
}

bool cs_held_exclusive(const DeviceCS& cs) noexcept {
    const Hold* hold = t_holds.find(&cs);
    return hold != nullptr && hold->exclusive != 0;
}

u32 cs_shared_depth(const DeviceCS& cs) noexcept {
    const Hold* hold = t_holds.find(&cs);
    return hold != nullptr ? hold->shared : 0;
}

void lane_acquire(ContextLane& lane) noexcept {
    ++t_holds.lane_requests;
    Hold& hold = t_holds.get(&lane, true);
    if (hold.lanes++ == 0) physical_lane(lane);
}

void lane_release(ContextLane& lane) noexcept {
    Hold* hold = t_holds.find(&lane);
    if (hold == nullptr || hold->lanes == 0) return;
    if (--hold->lanes == 0) physical_unlane(lane);
    t_holds.drop_if_empty(*hold);
}

u32 lane_depth(const ContextLane& lane) noexcept {
    const Hold* hold = t_holds.find(&lane);
    return hold != nullptr ? hold->lanes : 0;
}

bool thread_holds_any() noexcept { return t_holds.count != 0; }

DeviceCS* release_sole_shared_hold() noexcept {
    if (t_holds.count != 1) return nullptr;
    Hold& hold = t_holds.holds[0];
    if (hold.lane || hold.exclusive != 0 || hold.shared != 1) return nullptr;
    auto* cs = static_cast<DeviceCS*>(hold.lock);
    physical_unshared(*cs);
    t_holds.count = 0;
    return cs;
}

void retake_sole_shared_hold(DeviceCS* cs) noexcept {
    if (cs == nullptr) return;
    // Anything the released window acquired was balanced before it closed.
    Hold& hold = t_holds.get(cs, false);
    if (hold.shared++ == 0 && hold.exclusive == 0) physical_shared(*cs);
}

SuspendedHolds suspend_all() noexcept {
    SuspendedHolds out;
    out.count = t_holds.count;
    for (usize i = 0; i < t_holds.count; ++i) out.holds[i] = t_holds.holds[i];
    // Lanes first, then the critical sections (reverse rank order).
    for (usize i = 0; i < out.count; ++i) {
        const Hold& hold = out.holds[i];
        if (hold.lane && hold.lanes != 0) {
            physical_unlane(*static_cast<ContextLane*>(hold.lock));
        }
    }
    for (usize i = 0; i < out.count; ++i) {
        const Hold& hold = out.holds[i];
        if (hold.lane) continue;
        auto& cs = *static_cast<DeviceCS*>(hold.lock);
        if (hold.exclusive != 0) {
            physical_unexclusive(cs);
        } else if (hold.shared != 0) {
            physical_unshared(cs);
        }
    }
    t_holds.count = 0;
    return out;
}

void resume_all(const SuspendedHolds& saved) noexcept {
    // Whatever ran meanwhile was balanced; anything it left (a guest
    // callback that Entered and never Left) is kept alongside.
    for (usize i = 0; i < saved.count; ++i) {
        const Hold& hold = saved.holds[i];
        if (hold.lane) continue;
        auto& cs = *static_cast<DeviceCS*>(hold.lock);
        Hold& mine = t_holds.get(hold.lock, false);
        const bool had = mine.shared != 0 || mine.exclusive != 0;
        if (hold.exclusive != 0 && mine.exclusive == 0) {
            if (mine.shared != 0) physical_unshared(cs);
            physical_exclusive(cs);
        } else if (!had && hold.shared != 0) {
            physical_shared(cs);
        }
        mine.shared += hold.shared;
        mine.exclusive += hold.exclusive;
    }
    for (usize i = 0; i < saved.count; ++i) {
        const Hold& hold = saved.holds[i];
        if (!hold.lane) continue;
        Hold& mine = t_holds.get(hold.lock, true);
        if (mine.lanes == 0 && hold.lanes != 0) {
            physical_lane(*static_cast<ContextLane*>(hold.lock));
        }
        mine.lanes += hold.lanes;
    }
}

int& thread_entry_depth() noexcept {
    thread_local int depth = 0;
    return depth;
}

u64 thread_cs_requests() noexcept { return t_holds.cs_requests; }
u64 thread_lane_requests() noexcept { return t_holds.lane_requests; }

}  // namespace vitreo::winapi::graphics::graphics_locks
