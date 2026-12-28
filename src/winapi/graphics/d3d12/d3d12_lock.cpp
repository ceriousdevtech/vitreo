// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_lock.cpp
/// @brief FrontendRwLock (d3d12_lock.hpp).

#include "winapi/graphics/d3d12/d3d12_lock.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>

namespace vitreo::winapi::inline d3d12 {
namespace {

/// One thread's hold of one lock. A thread holds few frontend locks at once
/// (one per D3D12 frontend it is inside); a small table is enough.
struct Hold {
    const FrontendRwLock* lock{nullptr};
    u32 depth{0};
    bool recording_window{false};
    FrontendRwLock::Mode mode{FrontendRwLock::Mode::None};
};
constexpr usize kHolds = 8;

/// The reader counter a thread announces itself in.
std::atomic<u32> g_next_slot{0};

/// What the lock keeps of one thread, together: finding a thread_local is a
/// call, and a recording thread takes and gives up the lock for every command.
struct Thread {
    std::array<Hold, kHolds> holds{};
    u32 held{0};              ///< holds in use
    u32 slot{~u32{0}};        ///< ~0 until the first shared hold
    [[nodiscard]] u32 reader_slot() {
        if (slot == ~u32{0}) [[unlikely]] {
            slot = g_next_slot.fetch_add(1, std::memory_order_relaxed);
        }
        return slot;
    }
};
constinit thread_local Thread t_thread{};

Hold* find_hold(const FrontendRwLock* lock) {
    Thread& thread = t_thread;
    if (thread.held == 0) return nullptr;
    for (Hold& hold : thread.holds) {
        if (hold.lock == lock) return &hold;
    }
    return nullptr;
}

Hold& claim_hold(const FrontendRwLock* lock) {
    if (Hold* hold = find_hold(lock)) return *hold;
    Thread& thread = t_thread;
    for (Hold& hold : thread.holds) {
        if (hold.lock == nullptr) {
            hold.lock = lock;
            ++thread.held;
            return hold;
        }
    }
    std::fprintf(stderr, "[vitreo] d3d12: a thread holds more than %zu frontend "
                         "locks\n", kHolds);
    std::abort();
}

}  // namespace

FrontendRwLock::FrontendRwLock()
    : FrontendRwLock(std::chrono::milliseconds(
          switches::d3d12::d3d12_recording_drain.enabled() ? 1 : 0)) {}

bool FrontendRwLock::drained() const {
    for (const Slot& slot : m_slots) {
        if (slot.readers.load(std::memory_order_seq_cst) != 0) return false;
    }
    return true;
}

void FrontendRwLock::notify_writer() {
    // The lock/unlock orders this wake after the writer's predicate check
    // or before its wait: it cannot be lost.
    { std::lock_guard<std::mutex> lock(m_drain_mutex); }
    m_drain_cv.notify_all();
}

void FrontendRwLock::notify_readers() {
    { std::lock_guard<std::mutex> lock(m_admission_mutex); }
    m_admission_cv.notify_all();
}

bool FrontendRwLock::acquire_shared(bool recording) {
    Slot& slot = m_slots[t_thread.reader_slot() % kSlots];
    bool waited = false;
    for (;;) {
        slot.readers.fetch_add(1, std::memory_order_seq_cst);
        if (!m_writer.load(std::memory_order_seq_cst) ||
            (recording && m_recording_window.load(std::memory_order_seq_cst))) {
            return waited;
        }
        // A writer is in or draining: step back, then wait it out.
        slot.readers.fetch_sub(1, std::memory_order_seq_cst);
        notify_writer();
        waited = true;
        std::unique_lock<std::mutex> wait(m_admission_mutex);
        m_admission_cv.wait(wait, [&] {
            return !m_writer.load(std::memory_order_seq_cst) ||
                   (recording && m_recording_window.load(std::memory_order_seq_cst));
        });
    }
}

void FrontendRwLock::release_shared() {
    m_slots[t_thread.reader_slot() % kSlots].readers.fetch_sub(1, std::memory_order_seq_cst);
    if (m_writer.load(std::memory_order_seq_cst)) notify_writer();
}

FrontendRwLock::Brief FrontendRwLock::try_lock_shared(Mode mode) {
    Thread& thread = t_thread;
    // A thread inside another frontend is rare enough for the way that waits.
    if (thread.held != 0) return {};
    std::atomic<u32>& readers = m_slots[thread.reader_slot() % kSlots].readers;
    readers.fetch_add(1, std::memory_order_seq_cst);
    if (m_writer.load(std::memory_order_seq_cst) &&
        !(mode == Mode::Recording && m_recording_window.load(std::memory_order_seq_cst))) {
        // As acquire_shared steps back, without its wait.
        readers.fetch_sub(1, std::memory_order_seq_cst);
        notify_writer();
        return {};
    }
    thread.holds[0] = {this, 1, false, mode};
    thread.held = 1;
    return {&thread, &readers};
}

void FrontendRwLock::unlock_shared(Brief brief) {
    Thread& thread = *static_cast<Thread*>(brief.thread);
    Hold& hold = thread.holds[0];
    // Anything but the hold as it was taken (another depth, an upgrade).
    if (hold.lock != this || hold.depth != 1 || hold.mode == Mode::Exclusive) [[unlikely]] {
        unlock();
        return;
    }
    hold = {};
    --thread.held;
    brief.readers->fetch_sub(1, std::memory_order_seq_cst);
    if (m_writer.load(std::memory_order_seq_cst)) notify_writer();
}

bool FrontendRwLock::acquire_exclusive() {
    bool waited = false;
    if (!m_writer_mutex.try_lock()) {
        m_writer_mutex.lock();
        waited = true;
    }
    m_writer.store(true, std::memory_order_seq_cst);
    if (!drained()) {
        waited = true;
        const bool admit_recording = m_recording_drain_window.count() > 0;
        if (admit_recording) {
            m_recording_window.store(true, std::memory_order_seq_cst);
            notify_readers();
        }
        std::unique_lock<std::mutex> lock(m_drain_mutex);
        if (admit_recording) {
            m_drain_cv.wait_for(lock, m_recording_drain_window, [this] { return drained(); });
            // The writer still owns its reservation. A recorder that saw
            // admission open has already announced itself in a reader slot.
            m_recording_window.store(false, std::memory_order_seq_cst);
        }
        while (!drained()) {
            m_drain_cv.wait_for(lock, std::chrono::milliseconds(1));
        }
    }
    return waited;
}

void FrontendRwLock::release_exclusive() {
    m_writer.store(false, std::memory_order_seq_cst);
    m_writer_mutex.unlock();
    notify_readers();
}

bool FrontendRwLock::lock(Mode mode) {
    Hold& hold = claim_hold(this);
    if (hold.depth != 0) {
        // A callback into the frontend must regain full exclusion before it
        // can touch state outside the recording-only window.
        if (hold.recording_window) end_recording_window();
        if ((mode == Mode::Exclusive && hold.mode != Mode::Exclusive) ||
            (mode == Mode::Shared && hold.mode == Mode::Recording)) {
            // Upgrade: the outer shared frame continues under the stronger
            // hold until the outermost release.
            m_upgrades.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr, "[vitreo] d3d12: frontend lock upgraded from "
                                 "shared to exclusive\n");
            release_shared();
            (void)acquire_exclusive();
            hold.mode = Mode::Exclusive;
        }
        ++hold.depth;
        return false;
    }
    const bool waited =
        mode == Mode::Exclusive ? acquire_exclusive() : acquire_shared(mode == Mode::Recording);
    hold.mode = mode;
    hold.depth = 1;
    return waited;
}

void FrontendRwLock::unlock() {
    Hold* hold = find_hold(this);
    if (hold == nullptr || hold->depth == 0) return;
    if (hold->recording_window) end_recording_window();
    if (--hold->depth != 0) return;
    const Mode mode = hold->mode;
    hold->mode = Mode::None;
    hold->lock = nullptr;
    --t_thread.held;
    if (mode == Mode::Exclusive) {
        release_exclusive();
    } else {
        release_shared();
    }
}

bool FrontendRwLock::begin_recording_window() {
    Hold* hold = find_hold(this);
    if (hold == nullptr || hold->depth != 1 || hold->mode != Mode::Exclusive ||
        hold->recording_window) return false;
    hold->recording_window = true;
    m_recording_window.store(true, std::memory_order_seq_cst);
    notify_readers();
    return true;
}

void FrontendRwLock::end_recording_window() {
    Hold* hold = find_hold(this);
    if (hold == nullptr || !hold->recording_window) return;
    m_recording_window.store(false, std::memory_order_seq_cst);
    std::unique_lock<std::mutex> lock(m_drain_mutex);
    m_drain_cv.wait(lock, [&] { return drained(); });
    hold->recording_window = false;
}

u32 FrontendRwLock::depth() const {
    const Hold* hold = find_hold(this);
    return hold != nullptr ? hold->depth : 0u;
}

FrontendRwLock::Mode FrontendRwLock::mode() const {
    const Hold* hold = find_hold(this);
    return hold != nullptr && hold->depth != 0 ? hold->mode : Mode::None;
}

FrontendRwLock::Mode FrontendRwLock::release_if_outermost() {
    Hold* hold = find_hold(this);
    if (hold == nullptr || hold->depth != 1) return Mode::None;
    const Mode mode = hold->mode;
    unlock();
    return mode;
}

bool FrontendRwLock::reacquire(Mode mode) {
    if (mode == Mode::None) return false;
    return lock(mode);
}

FrontendRwLock::Suspended FrontendRwLock::suspend() {
    Hold* hold = find_hold(this);
    if (hold == nullptr || hold->depth == 0) return {};
    const Suspended held{hold->mode, hold->depth};
    hold->depth = 1;
    unlock();
    return held;
}

bool FrontendRwLock::resume(Suspended held) {
    if (held.mode == Mode::None || held.depth == 0) return false;
    const bool waited = lock(held.mode);
    claim_hold(this).depth = held.depth;
    return waited;
}

}  // namespace vitreo::winapi::d3d12
