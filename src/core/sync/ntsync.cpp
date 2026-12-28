/// @file ntsync.cpp
/// @brief Vitreo NT synchronization object manager -- implementation.
///

#include "core/sync/ntsync.hpp"

#include "core/sync/core_sync_switches.hpp"
#include "core/sync/timer_tick.hpp"
#include "core/sync/wait_attrib.hpp"
#include "core/sync/wait_pace.hpp"
#include "platform/host_address_wait.hpp"

#include <vitreo/ab_cycle.hpp>

#include <algorithm>
#include <array>

namespace vitreo::ntsync {

namespace {
constexpr std::uint32_t kParkWaiting = 0;
constexpr std::uint32_t kParkRecheck = 1;
constexpr std::uint32_t kParkGranted = 2;
constexpr std::uint32_t kParkAsleep = 3;
}  // namespace

namespace {
// Contention on ntsync's one global lock, and the size of the herd each signal
// wakes. Every sync object still shares `m_lock`, but each waiter parks on its
// OWN condition variable, registered against the objects it waits on, and a
// signal satisfies waits on the waiters' behalf and wakes only the threads it
// released. A broadcast to every waiter registered on the object would make
// each of them take the global mutex and scan its handles, and all but one go
// back to sleep. VITREO_NTSYNC_NOTIFY_ALL=1 adds that broadcast for a
// comparison; these counters show the difference.
struct NtsyncStats {
    bool on = switches::core_sync::ntsync_stats.enabled();
    std::atomic<std::uint64_t> acquires{0}, contended{0}, blocked_ns{0};
    std::atomic<std::uint64_t> notifies{0}, waits{0};
    std::atomic<int> waiters_now{0};
    std::atomic<int> waiters_max{0};
    /// How the parks ended: seen while watching, or after a sleep; and how
    /// long they lasted, up to 2, 4, 8 ... 512 us, and longer.
    std::atomic<std::uint64_t> watched{0}, slept{0};
    std::array<std::atomic<std::uint64_t>, 10> lengths{};
    void note_park(bool asleep, std::uint64_t ticks) {
        (asleep ? slept : watched).fetch_add(1, std::memory_order_relaxed);
        std::size_t bin = 0;
        while (bin + 1 < lengths.size() &&
               ticks > (std::uint64_t{2 * WaitPace::kTicksPerMicrosecond} << bin)) ++bin;
        lengths[bin].fetch_add(1, std::memory_order_relaxed);
    }
    void note_acquire(std::uint64_t blocked, bool was_contended) {
        const auto n = acquires.fetch_add(1) + 1;
        if (was_contended) {
            contended.fetch_add(1);
            blocked_ns.fetch_add(blocked);
        }
        if ((n % 2000) != 0) return;
        std::fprintf(stderr,
            "[ntsync] acquires=%llu contended=%llu (%.1f%%) avg_blocked=%.3fms "
            "waits=%llu notifies=%llu max_concurrent_waiters=%d\n",
            (unsigned long long)n, (unsigned long long)contended.load(),
            100.0 * static_cast<double>(contended.load()) /
                static_cast<double>(n),
            contended.load() ? static_cast<double>(blocked_ns.load()) /
                                   static_cast<double>(contended.load()) / 1e6
                             : 0.0,
            (unsigned long long)waits.load(),
            (unsigned long long)notifies.load(), waiters_max.load());
        if ((n % 200000) != 0) return;
        std::fprintf(stderr, "[ntsync] parks watched=%llu slept=%llu; ended within 2,4,..,512 us, later:",
                     (unsigned long long)watched.load(), (unsigned long long)slept.load());
        for (const auto& length : lengths) {
            std::fprintf(stderr, " %llu", (unsigned long long)length.load());
        }
        std::fprintf(stderr, "\n");
    }
    void enter_wait() {
        waits.fetch_add(1);
        const int now = waiters_now.fetch_add(1) + 1;
        int prev = waiters_max.load();
        while (now > prev && !waiters_max.compare_exchange_weak(prev, now)) {}
    }
    void leave_wait() { waiters_now.fetch_sub(1); }
};
NtsyncStats g_ntsync_stats;

// VITREO_WAIT_ATTRIB: who signalled an object last (m_lock held).
std::uint64_t g_attrib_seq = 0;
[[gnu::noinline]] void note_signal_attributed(Object& o) {
    o.attrib_signaller = wait_attrib::self_id();
    if (const wait_attrib::Role role = wait_attrib::current_role();
        role != wait_attrib::Role::None) {
        o.attrib_role = static_cast<std::uint8_t>(role);
    }
    o.attrib_seq = ++g_attrib_seq;
}
inline void note_signal(Object& o) {
    if (wait_attrib::on()) [[unlikely]] note_signal_attributed(o);
}
} // namespace


namespace {
// Signal-to-wake latency, gated on VITREO_WAKE_LATENCY. Reported as a running
// aggregate rather than a histogram so it is readable in a normal run log.
struct WakeLatency {
    const char* kind;
    std::atomic<bool> on{switches::core_sync::wake_latency.read_now()};
    std::atomic<std::uint64_t> n{0}, total_us{0}, max_us{0}, over_1ms{0}, over_10ms{0};
    void add(std::uint64_t us) {
        const auto c = n.fetch_add(1) + 1;
        total_us.fetch_add(us);
        if (us > 1000) over_1ms.fetch_add(1);
        if (us > 10000) over_10ms.fetch_add(1);
        auto m = max_us.load();
        while (us > m && !max_us.compare_exchange_weak(m, us)) {}
        if ((c % 2000) == 0) {
            std::fprintf(stderr,
                "[wake-latency] n=%llu avg=%.3fms max=%.3fms >1ms=%llu (%.1f%%) "
                ">10ms=%llu (%.1f%%) kind=%s\n",
                (unsigned long long)c,
                total_us.load() / 1000.0 / c,
                max_us.load() / 1000.0,
                (unsigned long long)over_1ms.load(),
                100.0 * over_1ms.load() / c,
                (unsigned long long)over_10ms.load(),
                100.0 * over_10ms.load() / c, kind);
        }
    }
    void add_since(std::chrono::steady_clock::time_point at,
                   std::uint32_t tid = 0) {
        if (!on.load(std::memory_order_relaxed) ||
            at.time_since_epoch().count() == 0) {
            return;
        }
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - at).count();
        if (us >= 0) {
            add(static_cast<std::uint64_t>(us));
            if (tid != 0 && us > 10000) {
                std::fprintf(stderr,
                    "[wake-latency-slow] kind=%s tid=%u delay=%.3fms\n",
                    kind, tid, us / 1000.0);
            }
        }
    }
};
WakeLatency g_wake{"ready"};
WakeLatency g_handoff{"handoff"};

/// When @p o was signaled, for that measurement alone: the clock is read
/// under m_lock.
inline void stamp_signal(Object& o) {
    if (g_wake.on.load(std::memory_order_relaxed)) {
        o.signaled_at = std::chrono::steady_clock::now();
    }
}
} // namespace

// =============================================================================
// Singleton
// =============================================================================

Manager& global() {
    // Intentionally leaked: see ntsync.hpp comment on global().
    static Manager* s_instance = new Manager();
    return *s_instance;
}

// =============================================================================
// Object creation / destruction
// =============================================================================

ObjectId Manager::allocate_locked(std::unique_ptr<Object> obj) {
    const ObjectId id = m_next_id++;
    if (id >= m_objects.size()) {
        m_objects.resize(static_cast<std::size_t>(id) + 1);
    }
    if (id >= m_object_waiters.size()) {
        m_object_waiters.resize(static_cast<std::size_t>(id) + 1);
    }
    m_objects[static_cast<std::size_t>(id)] = std::move(obj);
    return id;
}

ObjectId Manager::create_event(bool manual_reset, bool initial_state) {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    auto o = std::make_unique<Object>();
    o->type           = ObjType::Event;
    o->manual_reset   = manual_reset;
    o->signaled       = initial_state;
    return allocate_locked(std::move(o));
}

ObjectId Manager::create_mutex(bool initial_owner, std::uint32_t tid) {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    auto o = std::make_unique<Object>();
    o->type      = ObjType::Mutex;
    o->owner_tid = initial_owner ? tid : 0;
    o->recursion = initial_owner ? 1 : 0;
    return allocate_locked(std::move(o));
}

ObjectId Manager::create_semaphore(std::int32_t initial, std::int32_t maximum) {
    if (maximum < 1) maximum = 1;
    if (initial < 0) initial = 0;
    if (initial > maximum) initial = maximum;
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    auto o = std::make_unique<Object>();
    o->type      = ObjType::Semaphore;
    o->sem_count = initial;
    o->sem_max   = maximum;
    return allocate_locked(std::move(o));
}

ObjectId Manager::create_timer(bool manual_reset) {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    auto o = std::make_unique<Object>();
    o->type         = ObjType::Timer;
    o->manual_reset = manual_reset;
    o->signaled     = false;
    return allocate_locked(std::move(o));
}

void Manager::destroy(ObjectId id) {
    const SignalScope lk(*this);
    if (id != kInvalidId && id < m_objects.size()) {
        m_objects[static_cast<std::size_t>(id)].reset();
    }
    // Wake this object's waiters so they observe the disappearance. The
    // registration list is deliberately not cleared: the waiters own those
    // entries and remove them themselves on the way out.
    notify_locked(id);
}

bool Manager::exists(ObjectId id) const {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    return find_locked(id) != nullptr;
}

ObjType Manager::type_of(ObjectId id) const {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    const Object* o = find_locked(id);
    return o ? o->type : ObjType::Event;
}

std::optional<Object> Manager::snapshot(ObjectId id) const {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    const Object* o = find_locked(id);
    if (!o) return std::nullopt;
    return *o;
}

Object* Manager::find_locked(ObjectId id) {
    if (id == kInvalidId || id >= m_objects.size()) return nullptr;
    return m_objects[static_cast<std::size_t>(id)].get();
}

const Object* Manager::find_locked(ObjectId id) const {
    if (id == kInvalidId || id >= m_objects.size()) return nullptr;
    return m_objects[static_cast<std::size_t>(id)].get();
}

void Manager::set_host_wake(std::function<void()> fn) {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    m_host_wake = std::move(fn);
}

WakeCounters Manager::wake_counters() const {
    WakeCounters c;
    c.waits          = m_c_waits.load(std::memory_order_relaxed);
    c.wakes          = m_c_wakes.load(std::memory_order_relaxed);
    c.grants         = m_c_grants.load(std::memory_order_relaxed);
    c.spurious_wakes = m_c_spurious.load(std::memory_order_relaxed);
    c.notifies       = m_c_notifies.load(std::memory_order_relaxed);
    c.watched        = m_c_watched.load(std::memory_order_relaxed);
    return c;
}

/// VITREO_NTSYNC_NOTIFY_ALL=1 adds a wake of every registered waiter on top of
/// the handoff, so that the two can be compared in one run. Object state is
/// still handed off first: the knob changes who is woken, never who is
/// released.
[[nodiscard]] static bool notify_all_mode() noexcept {
    return switches::core_sync::ntsync_notify_all.enabled();
}

// -----------------------------------------------------------------------------
// Release: who a signal satisfies.
//
// Learn (SetEvent, PulseEvent, ReleaseSemaphore, ReleaseMutex,
// SetWaitableTimer, WaitForMultipleObjects):
//  * auto-reset event: "remains signaled until a single waiting thread is
//    released, at which time the system automatically sets the state to
//    nonsignaled"; manual-reset: "any number of waiting threads ... can be
//    released while the object's state is signaled". Synchronization and
//    manual-reset timers follow the same two rules.
//  * semaphore: "each time a waiting thread is released because of the
//    semaphore's signaled state, the count of the semaphore is decreased by
//    one" -- so ReleaseSemaphore(n) releases up to n waiters.
//  * mutex: ownership passes to one thread.
//  * PulseEvent: "releases only those threads that are waiting at the moment
//    it is called"; manual-reset "all waiting threads that can be released
//    immediately", auto-reset "a single waiting thread, even if multiple
//    threads are waiting"; a wait-all waiter whose other objects are not all
//    signaled is not released; the event is left nonsignaled either way.
//  * wait-all: "does not modify the states of the specified objects until the
//    states of all objects have been set to signaled".
//
// The order in which waiters are released is not documented by Learn. This
// implementation releases in registration order (FIFO): it is what the NT
// kernel's per-object wait-block list yields in practice, it is what a
// convoy of thread-pool workers expects (the longest-parked worker runs), and
// it makes the wake count testable.
//
// The release is a direct handoff performed by the SIGNALLER while it holds
// m_lock: it consumes the object on the waiter's behalf, records the result
// in the Waiter, and wakes that one thread. A woken thread therefore never
// finds "nothing to consume" -- the race that made every signal wake N
// threads so that N-1 could re-park -- and a waiter that times out cannot
// swallow a release: either the grant landed before it re-took m_lock (it
// returns the grant) or it had not landed (it unregisters and the next
// signal goes to the next waiter).
// -----------------------------------------------------------------------------

std::optional<std::uint32_t> Manager::satisfy_any_locked(const ObjectId* ids,
                                                         std::uint32_t count,
                                                         std::uint32_t tid,
                                                         ObjectId pulsed) {
    // Learn WaitForMultipleObjects: "checks the handles in the array in order
    // starting with index 0 ... returns the index of the first handle in the
    // array whose object was signaled".
    for (std::uint32_t i = 0; i < count; ++i) {
        Object* o = find_locked(ids[i]);
        if (o == nullptr) return std::nullopt;
        if (ids[i] == pulsed && pulsed != kInvalidId) {
            // A pulse in flight: released without consuming (the event is
            // nonsignaled by the time anyone looks).
            return WAIT_OBJECT_0 + i;
        }
        if (can_satisfy_locked(*o, tid)) {
            return consume_locked(*o, tid) + i;
        }
    }
    return std::nullopt;
}

std::optional<std::uint32_t> Manager::satisfy_all_locked(const ObjectId* ids,
                                                         std::uint32_t count,
                                                         std::uint32_t tid,
                                                         ObjectId pulsed,
                                                         bool commit) {
    // All-or-nothing: simulate consumption on shadow copies so duplicate
    // handles (e.g. same semaphore listed N times) are correctly accounted
    // for, and nothing is touched unless every object is satisfiable.
    m_scan.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        m_scan[i] = find_locked(ids[i]);
        if (m_scan[i] == nullptr) return std::nullopt;
    }
    m_shadow.clear();
    for (std::uint32_t i = 0; i < count; ++i) m_shadow.push_back(*m_scan[i]);
    for (std::uint32_t i = 0; i < count; ++i) {
        const bool is_pulsed = (pulsed != kInvalidId && ids[i] == pulsed);
        if (is_pulsed) continue;
        if (!can_satisfy_locked(m_shadow[i], tid)) return std::nullopt;
        (void)consume_locked(m_shadow[i], tid);
        for (std::uint32_t j = i + 1; j < count; ++j) {
            if (ids[j] == ids[i]) m_shadow[j] = m_shadow[i];
        }
    }
    if (!commit) return WAIT_OBJECT_0;
    // Commit for real; ownership is granted for every object. A wait-all
    // with any abandoned mutex returns WAIT_ABANDONED_0 itself, whatever
    // the mutex's index and however many are abandoned (handles_waits_probe
    // wfmo_all_abandoned_at{0,1,2}_of3, _at1_at2, _at0_at2: all 0x80).
    bool abandoned = false;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (pulsed != kInvalidId && ids[i] == pulsed) continue;
        if (consume_locked(*m_scan[i], tid) == WAIT_ABANDONED_0) {
            abandoned = true;
        }
    }
    return abandoned ? WAIT_ABANDONED_0 : WAIT_OBJECT_0;
}

bool Manager::try_grant_locked(Waiter& w, ObjectId pulsed) {
    if (w.granted) return false;
    // The latency of a handoff is measured when the released thread runs,
    // not here (consume_locked would otherwise record ~0 at grant time).
    m_granting = true;
    std::optional<std::uint32_t> r =
        w.wait_all ? satisfy_all_locked(w.ids, w.count, w.tid, pulsed, true)
                   : satisfy_any_locked(w.ids, w.count, w.tid, pulsed);
    m_granting = false;
    if (!r) return false;
    w.granted = true;
    w.result  = *r;
    m_c_grants.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void Manager::notify_locked(ObjectId id, ObjectId pulsed, bool signal) {
    if (g_ntsync_stats.on) g_ntsync_stats.notifies.fetch_add(1);
    m_c_notifies.fetch_add(1, std::memory_order_relaxed);
    // Caller holds m_lock, so a waiter cannot slip between its own state scan
    // and parking on its cv -- there is no lost-wakeup window. Each Waiter's cv
    // has exactly one thread on it, so notify_one is the whole wake.
    if (id != kInvalidId && id < m_object_waiters.size()) {
        Object* o = find_locked(id);
        auto& list = m_object_waiters[static_cast<std::size_t>(id)];
        if (o == nullptr) {
            // Destroyed under the waiters: they rescan and report WAIT_FAILED.
            for (Waiter* w : list) wake_locked(*w);
        } else {
            const bool is_pulse = (pulsed == id);
            // An auto-reset pulse releases exactly one thread; nothing else
            // needs an explicit budget, because consuming on a waiter's
            // behalf (auto-reset -> clear, semaphore -> count-1, mutex ->
            // owned) is what makes the next waiter ineligible.
            const bool one_shot = is_pulse && !o->manual_reset;
            // try_grant_locked never edits the list, so iterating by index
            // is exact; the waiters it granted are unregistered and woken
            // after the scan (finish_grant_locked).
            const std::size_t first_granted = m_granted_scratch.size();
            for (std::size_t k = 0; k < list.size(); ++k) {
                Waiter* w = list[k];
                if (w->granted) continue;
                if (w->notification_only || w->alert == id) {
                    wake_locked(*w);
                    continue;
                }
                if (!is_pulse && !can_satisfy_locked(*o, w->tid)) break;
                const auto released_at = o->signaled_at;
                if (try_grant_locked(*w, pulsed)) {
                    w->released_at = released_at;
                    m_granted_scratch.push_back(w);
                    if (one_shot) break;
                }
            }
            for (std::size_t k = first_granted; k < m_granted_scratch.size();
                 ++k) {
                finish_grant_locked(*m_granted_scratch[k]);
            }
            m_granted_scratch.resize(first_granted);
        }
    }
    if (notify_all_mode()) {
        notify_all_locked();
        return;
    }
    // Targeted: only a signal on an object the parked host thread armed.
    if (signal && m_host_wake && !m_host_armed.empty()) {
        for (const HostArm& arm : m_host_armed) {
            for (const ObjectId armed : arm.ids) {
                if (armed == id) {
                    if (diagnostics::wait_trace::on()) [[unlikely]] diagnostics::wait_trace::signalled(id);
                    m_host_wake();
                    return;
                }
            }
        }
    }
}

std::uint64_t Manager::arm_host_wake(std::uint32_t tid, const ObjectId* ids,
                                     std::uint32_t count) {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    const std::uint64_t token = m_next_host_arm++;
    m_host_armed.push_back(
        HostArm{token, tid, std::vector<ObjectId>(ids, ids + count)});
    return token;
}

void Manager::disarm_host_wake(std::uint64_t token) {
    if (token == 0) return;
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    const auto it = std::find_if(
        m_host_armed.begin(), m_host_armed.end(),
        [token](const HostArm& arm) { return arm.token == token; });
    if (it == m_host_armed.end()) return;
    const std::uint32_t tid = it->tid;
    m_host_armed.erase(it);
    const bool enclosing = std::any_of(
        m_host_armed.begin(), m_host_armed.end(),
        [tid](const HostArm& arm) { return arm.tid == tid; });
    if (enclosing && m_host_wake) m_host_wake();
}

void Manager::notify_all_locked() {
    for (Waiter* w : m_all_waiters) {
        wake_locked(*w);
    }
    if (m_host_wake) {
        m_host_wake();
    }
}

void Manager::finish_grant_locked(Waiter& w) {
    unregister_waiter_locked(w, w.ids, w.count);
    std::atomic<std::uint32_t>* const word = &w.park;
    if (word->load(std::memory_order_relaxed) == kParkAsleep) {
        w.granted_ticks = wait_ticks_now();
    }
    // Last touch of `w`: once the waiter sees kParkGranted it may return
    // and its frame (and `w`) is gone; the wake only names the address. A
    // waiter that still watches the word needs no wake.
    if (word->exchange(kParkGranted, std::memory_order_acq_rel) == kParkAsleep) {
        m_pending_wakes.push_back(word);
    }
}

namespace {
void send_wake(std::atomic<std::uint32_t>* word) {
    (void)::vitreo::platform::address_wake_any(word, sizeof(std::uint32_t),
                                               ::vitreo::platform::kAddressWakeNone);
}
}  // namespace

void Manager::flush_wakes_locked() {
    for (std::atomic<std::uint32_t>* const word : m_pending_wakes) send_wake(word);
    m_pending_wakes.clear();
}

Manager::SignalScope::~SignalScope() {
    std::vector<std::atomic<std::uint32_t>*>& queued = m_mgr.m_pending_wakes;
    std::array<std::atomic<std::uint32_t>*, 16> words;
    const std::size_t count = queued.size();
    // Releasing more than this at once is a broadcast (or an exiting thread's
    // mutexes); it keeps the lock rather than allocating.
    if (count > words.size()) m_mgr.flush_wakes_locked();
    const std::size_t later = queued.size();
    std::copy_n(queued.begin(), later, words.begin());
    queued.clear();
    m_mgr.m_lock.unlock();
    for (std::size_t i = 0; i < later; ++i) send_wake(words[i]);
}

void Manager::wake_locked(Waiter& w) {
    if (!w.notification_only) {
        // A rescan: the waiter takes m_lock again, so `w` outlives this. A
        // registered waiter is not granted yet, so no grant is overwritten.
        if (w.park.exchange(kParkRecheck, std::memory_order_acq_rel) ==
            kParkAsleep) {
            send_wake(&w.park);
        }
    }
    if (w.wake_word != nullptr) {
        // The word lives in a shared mapping and its owner parks with the
        // SHARED flag; waker and waiter must agree on it.
        w.wake_word->fetch_add(1, std::memory_order_acq_rel);
        (void)::vitreo::platform::address_wake_all(
            w.wake_word, sizeof(std::uint32_t), ::vitreo::platform::kAddressWakeShared);
    }
}

bool Manager::interrupted_locked(std::uint32_t tid) const {
    return !m_interrupted_tids.empty() &&
           std::find(m_interrupted_tids.begin(), m_interrupted_tids.end(),
                     tid) != m_interrupted_tids.end();
}

void Manager::register_waiter_locked(Waiter& w, const ObjectId* ids,
                                     std::uint32_t count) {
    if (w.registered) return;
    w.registered = true;
    w.all_index = m_all_waiters.size();
    m_all_waiters.push_back(&w);
    auto add = [&](ObjectId id) {
        if (id >= m_object_waiters.size()) {
            m_object_waiters.resize(static_cast<std::size_t>(id) + 1);
        }
        m_object_waiters[static_cast<std::size_t>(id)].push_back(&w);
    };
    for (std::uint32_t i = 0; i < count; ++i) {
        const ObjectId id = ids[i];
        if (id == kInvalidId) continue;
        // A wait may name the same handle twice; one registration is enough
        // and keeps unregistration exact.
        bool duplicate = false;
        for (std::uint32_t j = 0; j < i; ++j) {
            if (ids[j] == id) { duplicate = true; break; }
        }
        if (duplicate) continue;
        add(id);
    }
    if (w.alert != kInvalidId &&
        std::find(ids, ids + count, w.alert) == ids + count) {
        add(w.alert);
    }
}

void Manager::unregister_waiter_locked(Waiter& w, const ObjectId* ids,
                                       std::uint32_t count) {
    if (!w.registered) return;
    w.registered = false;
    auto remove = [&](ObjectId id) {
        if (id == kInvalidId || id >= m_object_waiters.size()) return;
        auto& list = m_object_waiters[static_cast<std::size_t>(id)];
        for (auto it = list.begin(); it != list.end(); ++it) {
            if (*it == &w) { list.erase(it); break; }
        }
    };
    for (std::uint32_t i = 0; i < count; ++i) remove(ids[i]);
    if (w.alert != kInvalidId &&
        std::find(ids, ids + count, w.alert) == ids + count) {
        remove(w.alert);
    }
    // Order in m_all_waiters is irrelevant (it only serves broadcasts):
    // swap-remove by the recorded position.
    const std::size_t at = w.all_index;
    if (at < m_all_waiters.size() && m_all_waiters[at] == &w) {
        Waiter* const last = m_all_waiters.back();
        m_all_waiters[at] = last;
        last->all_index = at;
        m_all_waiters.pop_back();
    }
}

void Manager::notify_waiters() {
    // Taking the same lock used by wait() prevents a lost wake between the
    // cancellation check and condition-variable parking. This one genuinely
    // must reach everyone: the predicate it asks waiters to re-check is
    // external to every object.
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    notify_all_locked();
}

void Manager::wake_host() {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    if (m_host_wake && !m_host_armed.empty()) m_host_wake();
}

// =============================================================================
// Signal / release
// =============================================================================

bool Manager::set_event(ObjectId id, bool* previous) {
    const SignalScope lk(*this);
    Object* o = find_locked(id);
    if (!o || (o->type != ObjType::Event && o->type != ObjType::Timer)) return false;
    if (previous) *previous = o->signaled;
    o->signaled = true;
    stamp_signal(*o);
    note_signal(*o);
    notify_locked(id);
    return true;
}

bool Manager::reset_event(ObjectId id, bool* previous) {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    Object* o = find_locked(id);
    if (!o || (o->type != ObjType::Event && o->type != ObjType::Timer)) return false;
    if (previous) *previous = o->signaled;
    o->signaled = false;
    return true;
}

bool Manager::pulse_event(ObjectId id, bool* previous) {
    const SignalScope lk(*this);
    Object* o = find_locked(id);
    if (!o || o->type != ObjType::Event) return false;
    if (previous) *previous = o->signaled;
    // Learn PulseEvent: release the threads waiting at this instant (one for
    // auto-reset, every immediately-releasable one for manual-reset), then
    // leave the event nonsignaled. The handoff releases them directly, so
    // the event's own state never has to be signaled for them to see it;
    // toggling `signaled` around a wake instead released nobody, because the
    // flag was already false again before any waiter could re-test it.
    stamp_signal(*o);
    note_signal(*o);
    notify_locked(id, /*pulsed=*/id);
    o->signaled = false;
    return true;
}

bool Manager::release_mutex(ObjectId id, std::uint32_t tid, std::int32_t* previous_count) {
    const SignalScope lk(*this);
    Object* o = find_locked(id);
    if (!o || o->type != ObjType::Mutex) return false;
    if (o->owner_tid != tid || o->recursion == 0) return false;
    if (previous_count) *previous_count = 1 - static_cast<std::int32_t>(o->recursion);
    if (--o->recursion == 0) {
        o->owner_tid = 0;
        stamp_signal(*o);
        note_signal(*o);
        notify_locked(id);
    }
    return true;
}

bool Manager::release_semaphore(ObjectId id, std::int32_t release_count,
                                std::int32_t* previous_out) {
    if (release_count <= 0) return false;
    const SignalScope lk(*this);
    Object* o = find_locked(id);
    if (!o || o->type != ObjType::Semaphore) return false;
    if (o->sem_count + release_count > o->sem_max) return false;
    if (previous_out) *previous_out = o->sem_count;
    o->sem_count += release_count;
    stamp_signal(*o);
    note_signal(*o);
    notify_locked(id);
    return true;
}

void Manager::signal_timer(ObjectId id) {
    (void)set_event(id);
}

void Manager::cancel_timer(ObjectId id) {
    (void)reset_event(id);
}

void Manager::interrupt_thread(std::uint32_t tid) {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    if (std::find(m_interrupted_tids.begin(), m_interrupted_tids.end(), tid) ==
        m_interrupted_tids.end()) {
        m_interrupted_tids.push_back(tid);
    }
    for (Waiter* w : m_all_waiters) wake_locked(*w);
}

void Manager::abandon_for_thread(std::uint32_t tid) {
    const SignalScope lk(*this);
    for (std::size_t index = 0; index < m_objects.size(); ++index) {
        auto& slot = m_objects[index];
        if (!slot) continue;
        Object& o = *slot;
        if (o.type == ObjType::Mutex && o.owner_tid == tid && o.recursion > 0) {
            o.owner_tid = 0;
            stamp_signal(o);
            o.recursion = 0;
            o.abandoned = true;
            note_signal(o);
            // Wake per abandoned mutex: the id IS the slot index.
            notify_locked(static_cast<ObjectId>(index));
        }
    }
}

// =============================================================================
// Wait -- atomic scan + commit
// =============================================================================

bool Manager::can_satisfy_locked(const Object& o, std::uint32_t tid) const {
    switch (o.type) {
        case ObjType::Event:
        case ObjType::Timer:
            return o.signaled;
        case ObjType::Mutex:
            return o.abandoned ||
                   o.recursion == 0 ||
                   o.owner_tid == tid;  // recursive entry
        case ObjType::Semaphore:
            return o.sem_count > 0;
    }
    return false;
}

std::uint32_t Manager::consume_locked(Object& o, std::uint32_t tid) {
    // Self-consume (the object was already satisfiable when the thread
    // looked): the gap is measured here. A handoff measures it when the
    // released thread actually runs, from Waiter::released_at.
    if (!m_granting) g_wake.add_since(o.signaled_at);
    o.signaled_at = {};
    switch (o.type) {
        case ObjType::Event:
        case ObjType::Timer:
            if (!o.manual_reset) o.signaled = false;
            return WAIT_OBJECT_0;
        case ObjType::Mutex: {
            bool was_abandoned = o.abandoned;
            o.abandoned = false;
            if (o.owner_tid == tid && o.recursion > 0) {
                ++o.recursion;
            } else {
                o.owner_tid = tid;
                o.recursion = 1;
            }
            return was_abandoned ? WAIT_ABANDONED_0 : WAIT_OBJECT_0;
        }
        case ObjType::Semaphore:
            --o.sem_count;
            return WAIT_OBJECT_0;
    }
    return WAIT_OBJECT_0;
}

bool Manager::probe(ObjectId id, std::uint32_t tid) const {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    const Object* o = find_locked(id);
    if (!o) return false;
    return can_satisfy_locked(*o, tid);
}

bool Manager::probe_all(const ObjectId* ids, std::uint32_t count,
                        std::uint32_t tid) {
    if (ids == nullptr || count == 0) return false;
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    return satisfy_all_locked(ids, count, tid, kInvalidId, /*commit=*/false)
        .has_value();
}

bool Manager::watch(Waiter& w, const ObjectId* ids, std::uint32_t count,
                    std::uint32_t tid, std::atomic<std::uint32_t>* word) {
    if (ids == nullptr || count == 0 || word == nullptr) return false;
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    for (std::uint32_t i = 0; i < count; ++i) {
        if (find_locked(ids[i]) == nullptr) return false;
    }
    w.ids = ids;
    w.count = count;
    w.tid = tid;
    w.notification_only = true;
    w.wake_word = word;
    register_waiter_locked(w, ids, count);
    m_c_waits.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void Manager::unwatch(Waiter& w) {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    unregister_waiter_locked(w, w.ids, w.count);
}

std::uint32_t Manager::watch_status(
    const Waiter& w, const std::atomic<bool>* cancel_requested) const {
    std::lock_guard<AdaptiveMutex> lk(m_lock);
    if ((cancel_requested != nullptr &&
         cancel_requested->load(std::memory_order_acquire)) ||
        interrupted_locked(w.tid)) {
        return WAIT_FAILED;
    }
    for (std::uint32_t i = 0; i < w.count; ++i) {
        if (find_locked(w.ids[i]) == nullptr) return WAIT_FAILED;
    }
    return WAIT_TIMEOUT;
}

std::uint32_t Manager::wait(const ObjectId* ids,
                            std::uint32_t   count,
                            bool            wait_all,
                            std::uint32_t   timeout_ms,
                            std::uint32_t   tid,
                            const std::atomic<bool>* cancel_requested,
                            std::uint64_t* blocked_ns,
                            ObjectId        alert) {
    if (wait_attrib::on()) [[unlikely]] {
        return wait_attributed(ids, count, wait_all, timeout_ms, tid, cancel_requested,
                               blocked_ns, alert);
    }
    return wait_unattributed(ids, count, wait_all, timeout_ms, tid, cancel_requested,
                             blocked_ns, alert);
}

std::uint32_t Manager::wait_attributed(const ObjectId* ids,
                                       std::uint32_t   count,
                                       bool            wait_all,
                                       std::uint32_t   timeout_ms,
                                       std::uint32_t   tid,
                                       const std::atomic<bool>* cancel_requested,
                                       std::uint64_t* blocked_ns,
                                       ObjectId        alert) {
    constexpr std::uint64_t kMinimumNs = 500'000;  // 0.5 ms
    const auto start = std::chrono::steady_clock::now();
    const std::uint32_t result = wait_unattributed(ids, count, wait_all, timeout_ms, tid,
                                                   cancel_requested, blocked_ns, alert);
    const auto waited = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count());
    if (waited < kMinimumNs || count == 0 || ids == nullptr) return result;
    std::uint32_t index = count;
    if (result == WAIT_TIMEOUT) {
        index = 0;
    } else if (result < WAIT_OBJECT_0 + count) {
        index = result - WAIT_OBJECT_0;
    } else if (result >= WAIT_ABANDONED_0 && result < WAIT_ABANDONED_0 + count) {
        index = result - WAIT_ABANDONED_0;
    }
    if (index >= count) return result;  // failed or alerted: not a wait on the set
    std::uint8_t kind = 0;
    std::uint32_t signaller = 0;
    {
        std::lock_guard<AdaptiveMutex> lk(m_lock);
        // A wait-all ends with the newest of its signals.
        const Object* chosen = find_locked(ids[index]);
        if (wait_all && result != WAIT_TIMEOUT) {
            for (std::uint32_t i = 0; i < count; ++i) {
                const Object* o = find_locked(ids[i]);
                if (o != nullptr && (chosen == nullptr || o->attrib_seq > chosen->attrib_seq)) {
                    chosen = o;
                }
            }
        }
        if (chosen == nullptr) return result;
        kind = wait_attrib::kind_code(static_cast<std::uint8_t>(chosen->type),
                                      static_cast<wait_attrib::Role>(chosen->attrib_role));
        if (result != WAIT_TIMEOUT) signaller = chosen->attrib_signaller;
    }
    wait_attrib::record(wait_attrib::self_id(tid), kind, signaller, waited);
    return result;
}

namespace {
/// The calling thread's pace for a wait on exactly these objects.
WaitPace& pace_of(const ObjectId* ids, std::uint32_t count) noexcept {
    thread_local ThreadWaitPaces paces;
    std::uint64_t key = ids[0];
    for (std::uint32_t i = 1; i < count; ++i) key = key * 31 + ids[i];
    return paces.of(key);
}
}  // namespace

std::uint32_t Manager::wait_unattributed(const ObjectId* ids,
                                         std::uint32_t   count,
                                         bool            wait_all,
                                         std::uint32_t   timeout_ms,
                                         std::uint32_t   tid,
                                         const std::atomic<bool>* cancel_requested,
                                         std::uint64_t* blocked_ns,
                                         ObjectId        alert) {
    if (count == 0 || ids == nullptr) return WAIT_FAILED;

    const bool infinite = (timeout_ms == INFINITE_TIMEOUT);
    std::chrono::steady_clock::time_point deadline{};
    if (!infinite && timeout_ms != 0) {
        deadline = end_on_timer_tick(std::chrono::steady_clock::now() +
                                     std::chrono::milliseconds(timeout_ms));
    }

    std::unique_lock<AdaptiveMutex> lk(m_lock, std::defer_lock);
    if (g_ntsync_stats.on) {
        const auto t0 = std::chrono::steady_clock::now();
        const bool got = lk.try_lock();
        if (!got) lk.lock();
        g_ntsync_stats.note_acquire(
            static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0).count()),
            !got);
    } else {
        lk.lock();
    }

    // Park on this thread's own condition variable, registered against the
    // objects it is waiting on, so a signal wakes only the threads that could
    // possibly be released by it. Registration and removal both happen under
    // m_lock; the guard is declared after `lk` so it unregisters while the
    // lock is still held, on every one of this function's many return paths.
    Waiter waiter;
    waiter.ids      = ids;
    waiter.count    = count;
    waiter.wait_all = wait_all;
    waiter.tid      = tid;
    waiter.alert    = alert;
    // Registration happens only right before the first park, so a wait
    // satisfied on its first scan never touches the waiter lists. A waiter
    // a signaller granted was unregistered by it and returns without m_lock:
    // the destructor then sees `registered` false and touches nothing.
    struct Registration {
        Manager& mgr;
        Waiter& w;
        const ObjectId* ids;
        std::uint32_t count;
        ~Registration() {
            if (w.registered) mgr.unregister_waiter_locked(w, ids, count);
        }
    } registration{*this, waiter, ids, count};

    bool parked = false;
    WaitPace* pace = nullptr;
    std::uint64_t parked_at = 0;
    bool asleep = false;
    const auto note_length = [&](std::uint64_t ended_at) {
        pace->note(ended_at - parked_at);
        if (g_ntsync_stats.on) g_ntsync_stats.note_park(asleep, ended_at - parked_at);
    };
    while (true) {
        // A signaller satisfied this wait on our behalf while we were parked:
        // the object state is already consumed, so this is the only answer
        // that does not lose a release -- it outranks a deadline that passed
        // in the meantime and even a cancellation that landed after it.
        if (waiter.granted) {
            g_handoff.add_since(waiter.released_at, waiter.tid);
            return waiter.result;
        }
        // Process teardown is a host-lifetime boundary, not a synthetic signal
        // on any guest object. Return through the callback loop without
        // consuming event/semaphore/mutex state.
        if (cancel_requested != nullptr &&
            cancel_requested->load(std::memory_order_acquire)) {
            return WAIT_FAILED;
        }
        if (!m_interrupted_tids.empty() &&
            std::find(m_interrupted_tids.begin(), m_interrupted_tids.end(),
                      tid) != m_interrupted_tids.end()) {
            return WAIT_FAILED;
        }

        // ---- Scan: validate all handles + decide whether wait can succeed.
        for (std::uint32_t i = 0; i < count; ++i) {
            if (find_locked(ids[i]) == nullptr) return WAIT_FAILED;
        }
        // Self-consume. This thread is still registered until the
        // Registration guard runs, so it is marked finished before the
        // post-consume notify below: otherwise notify_locked() would find
        // its own Waiter in the list and hand it a second unit (a semaphore
        // count stolen, a mutex recursion inflated).
        std::optional<std::uint32_t> self;
        if (wait_all) {
            self = satisfy_all_locked(ids, count, tid, kInvalidId,
                                      /*commit=*/true);
        } else {
            // Wait-any: take the first satisfiable object.
            self = satisfy_any_locked(ids, count, tid, kInvalidId);
        }
        if (self) {
            waiter.granted = true;
            waiter.result  = *self;
            // Consumption only ever reduces what an object can satisfy, so
            // this releases nobody under the handoff; it is kept for the
            // VITREO_NTSYNC_NOTIFY_ALL comparison, where it is the broadcast.
            if (wait_all) {
                for (std::uint32_t i = 0; i < count; ++i) {
                    notify_locked(ids[i], kInvalidId, /*signal=*/false);
                }
            } else {
                notify_locked(ids[(*self >= WAIT_ABANDONED_0)
                                      ? (*self - WAIT_ABANDONED_0)
                                      : (*self - WAIT_OBJECT_0)],
                              kInvalidId, /*signal=*/false);
            }
            flush_wakes_locked();
            return *self;
        }
        if (alert != kInvalidId) {
            const Object* a = find_locked(alert);
            if (a == nullptr) return WAIT_FAILED;
            if (can_satisfy_locked(*a, tid)) return WAIT_ALERTED;
        }

        // ---- Not satisfied -- block or report timeout.
        if (timeout_ms == 0) return WAIT_TIMEOUT;
        // Before the first park the deadline was only just set; the park
        // below looks at it again.
        if (parked && !infinite &&
            std::chrono::steady_clock::now() >= deadline) {
            note_length(wait_ticks_now());
            return WAIT_TIMEOUT;
        }
        if (parked) {
            // Woken, nothing granted, nothing to consume, nothing ended the
            // wait: the herd case the handoff exists to remove.
            m_c_spurious.fetch_add(1, std::memory_order_relaxed);
        } else {
            m_c_waits.fetch_add(1, std::memory_order_relaxed);
        }
        if (g_ntsync_stats.on) g_ntsync_stats.enter_wait();
        const auto blocked_at = blocked_ns != nullptr
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
        register_waiter_locked(waiter, ids, count);
        waiter.park.store(kParkWaiting, std::memory_order_relaxed);
        lk.unlock();
        // Park on the waiter's own word: watch it first where this thread's
        // waits on these objects are short ones (wait_pace.hpp).
        std::uint32_t seen = kParkWaiting;
        if (!parked) {
            pace = &pace_of(ids, count);
            parked_at = wait_ticks_now();
            const std::uint32_t watch = pace->watch_ticks();
            if (watch != 0 && !diagnostics::ab_cycle_off("nt-watch")) {
                seen = watch_word(waiter.park, kParkWaiting, watch);
            }
        }
        // Then sleep on it. A signaller stores kParkRecheck or kParkGranted
        // before waking it, so a store that lands before the sleep makes the
        // kernel return at once (the value differs), and one that lands
        // before the word says kParkAsleep makes no system call at all.
        if (seen == kParkWaiting) {
            asleep = waiter.park.compare_exchange_strong(
                seen, kParkAsleep, std::memory_order_acq_rel,
                std::memory_order_acquire);
        }
        if (!asleep) m_c_watched.fetch_add(1, std::memory_order_relaxed);
        const diagnostics::wait_trace::Reason why(
            diagnostics::wait_trace::Kind::NtObject,
            ids[0] | (std::uint64_t{count} << 48));
        while (waiter.park.load(std::memory_order_acquire) == kParkAsleep) {
            // Bounded parks, as srw_word does: a lost wake cannot strand
            // the thread, and the deadline is honoured to the nanosecond.
            std::uint64_t park_ns = 1'000'000'000ull;
            if (!infinite) {
                const auto left =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        deadline - std::chrono::steady_clock::now()).count();
                if (left <= 0) break;
                if (static_cast<std::uint64_t>(left) < park_ns) {
                    park_ns = static_cast<std::uint64_t>(left);
                }
            }
            (void)::vitreo::platform::address_wait_with_timeout(
                &waiter.park, kParkAsleep, sizeof(std::uint32_t),
                ::vitreo::platform::kAddressWaitNone, OS_CLOCK_MACH_ABSOLUTE_TIME,
                park_ns);
        }
        parked = true;
        m_c_wakes.fetch_add(1, std::memory_order_relaxed);
        if (blocked_ns != nullptr) {
            *blocked_ns += static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - blocked_at).count());
        }
        if (g_ntsync_stats.on) g_ntsync_stats.leave_wait();
        if (waiter.park.load(std::memory_order_acquire) == kParkGranted) {
            // Granted and unregistered by the signaller: no lock needed.
            note_length(waiter.granted_ticks != 0 ? waiter.granted_ticks
                                                  : wait_ticks_now());
            g_handoff.add_since(waiter.released_at, waiter.tid);
            return waiter.result;
        }
        lk.lock();
        // Loop: return a grant that landed after a timeout, or re-scan.
    }
}

} // namespace vitreo::ntsync
