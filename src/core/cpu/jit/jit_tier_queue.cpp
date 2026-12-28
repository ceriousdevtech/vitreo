// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_tier_queue.cpp
/// @brief Tier-1 compiles that guest threads leave to helper threads.

#include "jit_tier_queue.hpp"

#include "jit_code_arena.hpp"
#include "jit_compiler.hpp"

#include <dispatch/dispatch.h>
#include <os/lock.h>
#include <pthread.h>
#include <pthread/qos.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <vector>

namespace vitreo::cpu::jit {

namespace {

u64 ticks() noexcept { return __builtin_arm_rsr64("cntvct_el0"); }

bool older_than(u64 asked_at, u32 microseconds) noexcept {
    static const u64 per_second = __builtin_arm_rsr64("cntfrq_el0");
    return ticks() - asked_at >= per_second * microseconds / 1000000;
}

/// Lends the holder the class of the thread that waits: a helper that lost
/// its core with the lock would otherwise keep a guest thread standing.
class QueueLock {
public:
    explicit QueueLock(os_unfair_lock& lock) noexcept : m_lock(lock) {
        os_unfair_lock_lock(&m_lock);
    }
    ~QueueLock() { os_unfair_lock_unlock(&m_lock); }
    QueueLock(const QueueLock&) = delete;
    QueueLock& operator=(const QueueLock&) = delete;

private:
    os_unfair_lock& m_lock;
};

struct Entry {
    QueuedTier1 job;
    u64 asked_at{0};
    bool running{false};
    /// Tier slots that asked. A slot that finds no room asks again later.
    u32 slot_count{0};
    std::array<u32, 7> slots{};

    [[nodiscard]] bool same(const QueuedTier1& other) const noexcept {
        return job.start == other.start && job.code_hash == other.code_hash;
    }
    /// False when @p slot had asked before.
    bool add(u32 slot) noexcept {
        const auto end = slots.begin() + slot_count;
        if (std::find(slots.begin(), end, slot) != end) return false;
        if (slot_count < slots.size()) slots[slot_count++] = slot;
        return true;
    }
};

struct Helper {
    pthread_t thread{nullptr};
    pthread_override_t raised{nullptr};
};

struct State {
    os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    const GuestMemory* memory{nullptr};  ///< null: closed
    std::vector<Entry> entries;          ///< oldest first; running ones too
    usize waiting{0};
    std::array<Helper, Tier1Queue::kMaxHelpers> helpers{};
    /// One count per queued request; a taken-back one leaves its count.
    dispatch_semaphore_t work{dispatch_semaphore_create(0)};
};

/// Never destroyed: a guest thread may still ask while the host process exits.
State& state() {
    static State* const s = new State();
    return *s;
}

std::atomic<bool> g_open{false};

struct Counts {
    std::atomic<u64> queued{0};
    std::atomic<u64> ready{0};
    std::atomic<u64> retried{0};
    std::atomic<u64> taken_back{0};
    std::atomic<u64> raised{0};
    std::atomic<u64> refused{0};
};
Counts g_counts;

void bump(std::atomic<u64>& a) noexcept { a.fetch_add(1, std::memory_order_relaxed); }

// ---- The helpers' class. All under the lock. --------------------------------

/// Every helper, and not only the one that has the old request: one that
/// sleeps or stands still has to come for those that wait.
void raise_helpers(State& s) noexcept {
    bool any = false;
    for (Helper& h : s.helpers) {
        if (h.thread == nullptr || h.raised != nullptr) continue;
        h.raised = pthread_override_qos_class_start_np(h.thread, QOS_CLASS_USER_INITIATED, 0);
        any = any || h.raised != nullptr;
    }
    if (any) bump(g_counts.raised);
}

Helper* find_helper(State& s, pthread_t thread) noexcept {
    const auto it = std::find_if(s.helpers.begin(), s.helpers.end(), [&](const Helper& h) {
        return h.thread != nullptr && pthread_equal(h.thread, thread) != 0;
    });
    return it == s.helpers.end() ? nullptr : &*it;
}

Helper* this_helper(State& s) noexcept { return find_helper(s, pthread_self()); }

void lower(Helper& h) noexcept {
    if (h.raised != nullptr) (void)pthread_override_qos_class_end_np(h.raised);
    h.raised = nullptr;
}

/// The calling helper is between two requests: raised only while one is old.
void settle(State& s) noexcept {
    Helper* const self = this_helper(s);
    if (self == nullptr || self->raised == nullptr) return;
    const bool old = std::any_of(s.entries.begin(), s.entries.end(), [](const Entry& e) {
        return !e.running && older_than(e.asked_at, Tier1Queue::kPatienceUs);
    });
    if (!old) lower(*self);
}

}  // namespace

Tier1Queue::Answer Tier1Queue::ask(const GuestMemory& memory, const QueuedTier1& job,
                                   u32 slot) {
    if (!g_open.load(std::memory_order_acquire)) return Answer::Compile;
    State& s = state();
    {
        const QueueLock guard(s.lock);
        if (s.memory != &memory) return Answer::Compile;
        const auto it = std::find_if(s.entries.begin(), s.entries.end(),
                                     [&](const Entry& e) { return e.same(job); });
        if (it != s.entries.end()) {
            // Asking again is the sign of a hot block only after the wait: a
            // counter's plain store may undo the one that began it.
            const bool first = it->add(slot);
            if (!older_than(it->asked_at, kPatienceUs)) return Answer::Wait;
            if (first || it->running || !older_than(it->asked_at, kTakeOverUs)) {
                raise_helpers(s);
                return Answer::Wait;
            }
            s.entries.erase(it);
            --s.waiting;
            bump(g_counts.taken_back);
            return Answer::Compile;
        }
        if (s.waiting >= kMaxWaiting || JitCodeArena::behind_game()) {
            bump(g_counts.refused);
            return Answer::Compile;
        }
        Entry entry;
        entry.job = job;
        entry.asked_at = ticks();
        (void)entry.add(slot);
        s.entries.push_back(entry);
        ++s.waiting;
    }
    bump(g_counts.queued);
    dispatch_semaphore_signal(s.work);
    return Answer::Wait;
}

bool Tier1Queue::pending(const GuestMemory& memory, GuestAddr start,
                         u64 code_hash) noexcept {
    if (!g_open.load(std::memory_order_acquire)) return false;
    State& s = state();
    const QueueLock guard(s.lock);
    if (s.memory != &memory) return false;
    const QueuedTier1 wanted{start, code_hash};
    return std::any_of(s.entries.begin(), s.entries.end(),
                       [&](const Entry& e) { return e.same(wanted); });
}

void Tier1Queue::open(const GuestMemory& memory) noexcept {
    State& s = state();
    const QueueLock guard(s.lock);
    s.memory = &memory;
    s.entries.clear();
    s.entries.reserve(kMaxWaiting + 16);
    s.waiting = 0;
    g_open.store(true, std::memory_order_release);
}

void Tier1Queue::close() noexcept {
    State& s = state();
    {
        const QueueLock guard(s.lock);
        g_open.store(false, std::memory_order_release);
        s.memory = nullptr;
        s.entries.clear();
        s.waiting = 0;
        raise_helpers(s);
    }
    dispatch_semaphore_signal(s.work);
}

void Tier1Queue::enlist(pthread_t helper) noexcept {
    State& s = state();
    const QueueLock guard(s.lock);
    if (find_helper(s, helper) != nullptr) return;
    const auto it = std::find_if(s.helpers.begin(), s.helpers.end(),
                                 [](const Helper& h) { return h.thread == nullptr; });
    if (it != s.helpers.end()) it->thread = helper;
}

bool Tier1Queue::take(QueuedTier1& out) noexcept {
    State& s = state();
    {
        const QueueLock guard(s.lock);
        settle(s);
    }
    for (;;) {
        dispatch_semaphore_wait(s.work, DISPATCH_TIME_FOREVER);
        {
            const QueueLock guard(s.lock);
            if (s.memory != nullptr) {
                const auto it = std::find_if(s.entries.begin(), s.entries.end(),
                                             [](const Entry& e) { return !e.running; });
                if (it == s.entries.end()) {  // taken back
                    settle(s);
                    continue;
                }
                it->running = true;
                --s.waiting;
                out = it->job;
                return true;
            }
            if (Helper* const self = this_helper(s)) {
                lower(*self);
                self->thread = nullptr;
            }
        }
        dispatch_semaphore_signal(s.work);  // closed: pass it on
        return false;
    }
}

void Tier1Queue::finished(const QueuedTier1& job, bool ready) noexcept {
    State& s = state();
    Entry done;
    {
        const QueueLock guard(s.lock);
        const auto it = std::find_if(s.entries.begin(), s.entries.end(),
                                     [&](const Entry& e) { return e.running && e.same(job); });
        if (it == s.entries.end()) return;  // closed meanwhile
        done = *it;
        s.entries.erase(it);
    }
    bump(ready ? g_counts.ready : g_counts.retried);
    if (!ready) return;
    u32* const counters = JitCompiler::tier_counter_base();
    if (counters == nullptr) return;
    for (u32 i = 0; i < done.slot_count; ++i) {
        __atomic_store_n(&counters[done.slots[i]], 0u, __ATOMIC_RELAXED);
    }
}

Tier1Queue::Urgent::Urgent(bool helper) noexcept : m_raised(helper) {
    if (m_raised) (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
}

Tier1Queue::Urgent::~Urgent() {
    if (m_raised) (void)pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
}

Tier1Queue::Stats Tier1Queue::stats() noexcept {
    const auto ld = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    return {ld(g_counts.queued), ld(g_counts.ready), ld(g_counts.retried),
            ld(g_counts.taken_back), ld(g_counts.raised), ld(g_counts.refused)};
}

}  // namespace vitreo::cpu::jit
