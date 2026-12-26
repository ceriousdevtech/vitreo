#pragma once

/// @file ntsync.hpp
/// @brief Vitreo NT synchronization object manager.
///
///  * Centralized object manager for Event / Mutex / Semaphore / Timer
///  * Single global lock for atomic wait resolution, with PER-WAITER condition
///    variables registered on the objects each thread is actually waiting on
///  * Direct handoff: the signaller satisfies waits on the waiters' behalf
///    under the global lock and wakes only the threads it released
///  * Atomic WaitForMultipleObjects (wait-any AND wait-all) with no partial
///    state consumption
///  * Auto-reset event "consume on wake" is performed under the global lock
///  * Recursive Windows-style mutex with abandoned-mutex support
///  * Counting semaphore with bounded maximum
///
/// Host primitives (std::mutex / std::condition_variable) are *internal
/// implementation helpers only* -- they are not exposed as Windows objects.

#include "adaptive_mutex.hpp"

#include <vitreo/common.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace vitreo::ntsync {

enum class ObjType : std::uint8_t {
    Event,
    Mutex,
    Semaphore,
    Timer,
};

using ObjectId = std::uint64_t;
constexpr ObjectId kInvalidId = 0;

// Win32-compatible wait return values.
constexpr std::uint32_t WAIT_OBJECT_0    = 0x00000000u;
constexpr std::uint32_t WAIT_ABANDONED_0 = 0x00000080u;
constexpr std::uint32_t WAIT_TIMEOUT     = 0x00000102u;
constexpr std::uint32_t WAIT_FAILED      = 0xFFFFFFFFu;
constexpr std::uint32_t INFINITE_TIMEOUT = 0xFFFFFFFFu;
/// wait() ended by its alert object; the value of Win32 WAIT_IO_COMPLETION
/// (Learn WaitForMultipleObjectsEx), the result an alertable wait reports.
constexpr std::uint32_t WAIT_ALERTED     = 0x000000C0u;

struct Object {
    ObjType type;
    // -- Event / Timer ------------------------------------------------------
    bool manual_reset = false;
    bool signaled     = false;
    // -- Mutex --------------------------------------------------------------
    std::uint32_t owner_tid = 0;
    std::uint32_t recursion = 0;
    bool abandoned          = false;
    // -- Semaphore ----------------------------------------------------------
    std::int32_t sem_count = 0;
    std::int32_t sem_max   = 0;
    // When this object last became satisfiable. Measuring the gap between that
    // instant and the moment a waiter actually consumes it separates "the
    // producer was slow" from "Vitreo woke the waiter slowly" -- the two look
    // identical from the guest's side, and only one of them is ours to fix.
    std::chrono::steady_clock::time_point signaled_at{};
    // -- VITREO_WAIT_ATTRIB (wait_attrib.hpp) --------------------------------
    /// The attribution id of the thread that last set / released it, the
    /// role that thread's signal scope gave it, and a sequence number of the
    /// signal (the newest one ends a wait-all).
    std::uint32_t attrib_signaller = 0;
    std::uint8_t  attrib_role      = 0;
    std::uint64_t attrib_seq       = 0;
};

/// Always-on wake accounting (relaxed atomics, no env gate). `spurious_wakes`
/// counts the times a parked thread was woken, found nothing to consume and
/// no reason to return, and parked again; with direct handoff that is zero
/// for every signal, and nonzero only under VITREO_NTSYNC_NOTIFY_ALL.
struct WakeCounters {
    std::uint64_t waits = 0;          ///< Manager::wait() parks and watch() registrations.
    std::uint64_t wakes = 0;          ///< cv wakeups (any cause).
    std::uint64_t grants = 0;         ///< waits satisfied by a signaller.
    std::uint64_t spurious_wakes = 0; ///< wakeups that re-parked unsatisfied.
    std::uint64_t notifies = 0;       ///< notify_locked() calls.
    std::uint64_t watched = 0;        ///< wait() parks that ended without a sleep.
};

class Manager {
public:
    Manager() = default;
    Manager(const Manager&)            = delete;
    Manager& operator=(const Manager&) = delete;

    // -- Object creation ----------------------------------------------------
    ObjectId create_event(bool manual_reset, bool initial_state);
    ObjectId create_mutex(bool initial_owner, std::uint32_t owner_tid);
    ObjectId create_semaphore(std::int32_t initial_count,
                              std::int32_t maximum_count);
    ObjectId create_timer(bool manual_reset);

    void destroy(ObjectId id);
    bool   exists(ObjectId id) const;
    ObjType type_of(ObjectId id) const;
    /// Return a consistent copy of an object's current observable state.
    /// Used when a process-local object must be promoted to the cross-process
    /// backend for DuplicateHandle.
    [[nodiscard]] std::optional<Object> snapshot(ObjectId id) const;

    // -- Signal / release ---------------------------------------------------
    /// @p previous (optional) receives the state before the change, taken
    /// under the same lock (NtSetEvent / NtResetEvent / NtPulseEvent
    /// PreviousState).
    bool set_event(ObjectId id, bool* previous = nullptr);
    bool reset_event(ObjectId id, bool* previous = nullptr);
    bool pulse_event(ObjectId id, bool* previous = nullptr);
    /// @p previous_count receives the mutant count before the release
    /// (1 - recursion: 0 when owned once), as NtReleaseMutant reports it.
    bool release_mutex(ObjectId id, std::uint32_t tid, std::int32_t* previous_count = nullptr);
    bool release_semaphore(ObjectId id, std::int32_t release_count,
                           std::int32_t* previous_out);
    void signal_timer(ObjectId id);
    void cancel_timer(ObjectId id);

    // Called from thread teardown -- marks any mutex owned by `tid` as abandoned.
    void abandon_for_thread(std::uint32_t tid);

    /// TerminateThread: every current and future wait by `tid` returns
    /// WAIT_FAILED without consuming object state. The thread will never run
    /// guest code again, so nothing may keep its host thread parked.
    void interrupt_thread(std::uint32_t tid);

    // -- Wait ---------------------------------------------------------------
    /// Atomic wait on 1..N objects.
    ///   wait_all=false → wait-any; returns WAIT_OBJECT_0+i / WAIT_ABANDONED_0+i.
    ///   wait_all=true  → wait-all; returns WAIT_OBJECT_0 (always 0).
    /// `timeout_ms == INFINITE_TIMEOUT` waits forever.
    /// `alert`, when valid, is an object outside the wait set (an alertable
    /// wait's APC event): while the set cannot be satisfied, its signaled
    /// state ends the wait with WAIT_ALERTED. It is never consumed and never
    /// counts towards the set, so a wait-all keeps its all-or-nothing rule.
    /// Returns WAIT_TIMEOUT, WAIT_FAILED, WAIT_ALERTED, or success codes.
    std::uint32_t wait(const ObjectId* ids,
                       std::uint32_t   count,
                       bool            wait_all,
                       std::uint32_t   timeout_ms,
                       std::uint32_t   current_tid,
                       const std::atomic<bool>* cancel_requested = nullptr,
                       std::uint64_t* blocked_ns = nullptr,
                       ObjectId        alert = kInvalidId);

    /// Wake blocked waiters so they can re-check an external cancellation
    /// predicate. This does not alter any Windows-visible object state.
    void notify_waiters();

    /// An object outside this manager was signaled (one that is shared
    /// between processes and wakes its own waiters). The only thread that
    /// may have to hear of it from here is a host thread parked in its run
    /// loop (arm_host_wake()); every waiter of this manager sleeps on.
    void wake_host();

    /// Non-consuming: true when a wait-all on @p ids by @p tid could be
    /// satisfied now (duplicates accounted for), false otherwise or when an
    /// id does not exist.
    [[nodiscard]] bool probe_all(const ObjectId* ids, std::uint32_t count,
                                 std::uint32_t tid);

    struct Waiter;
    /// Watch for a wait that spans another object backend. Registers @p w,
    /// notification-only, on @p ids: from then on every signal, release,
    /// abandonment or destruction of one of them, interrupt_thread(@p tid)
    /// and notify_waiters() bump @p word and wake it with a shared address
    /// wake. Nothing is consumed or acquired; the caller parks on @p word and
    /// resolves the whole Windows wait itself after every wake. @p ids must
    /// stay valid until unwatch(). Returns false, registering nothing, when
    /// an id does not exist.
    bool watch(Waiter& w, const ObjectId* ids, std::uint32_t count,
               std::uint32_t tid, std::atomic<std::uint32_t>* word);
    void unwatch(Waiter& w);
    /// For a registered watch: WAIT_FAILED when a watched object is gone,
    /// the watcher's thread was interrupted or @p cancel_requested is set;
    /// otherwise WAIT_TIMEOUT.
    [[nodiscard]] std::uint32_t watch_status(
        const Waiter& w, const std::atomic<bool>* cancel_requested) const;

    /// Optional host callback fired on every waiter wake (SetEvent, release,
    /// …). Used so the AppKit thread can leave CFRunLoop when a guest event
    /// signals instead of remaining in pthread_cond_wait.
    void set_host_wake(std::function<void()> fn);
    /// The host (AppKit) thread cannot park on a Waiter cv; it parks in its
    /// run loop. Before it does, it arms the objects it is waiting on here so
    /// that only a signal on one of them fires the host wake. An unconditional
    /// host wake on every notify wakes the AppKit thread at the process-wide
    /// signal rate (launcher login 25.7 s -> 37 s, CPU-s 55 -> 90).
    ///
    /// Arms nest: a wait that runs inside another wait's arm-to-park window
    /// (a sent message or hook dispatched by its readiness check) adds its
    /// own arm, and a signal on any armed object of any open arm fires the
    /// wake. Each arm returns a token that disarms exactly that arm.
    [[nodiscard]] std::uint64_t arm_host_wake(std::uint32_t tid,
                                              const ObjectId* ids,
                                              std::uint32_t count);
    /// Closes the arm @p token (0 is a no-op). When the thread still has an
    /// enclosing arm, the host wake fires: the inner wait's park may have
    /// consumed a wake meant for the enclosing one, which must re-probe.
    void disarm_host_wake(std::uint64_t token);

    /// Non-consuming probe -- returns true if the object would currently
    /// satisfy a wait for `tid`.  Used for status queries.
    bool probe(ObjectId id, std::uint32_t tid) const;

    /// Snapshot of the always-on wake counters.
    [[nodiscard]] WakeCounters wake_counters() const;

    /// One parked thread. Lives on that thread's stack for the duration of
    /// Manager::wait() and is registered, under m_lock, against every object
    /// it is waiting on.
    ///
    /// A single condition variable for the whole manager broadcasts every
    /// SetEvent to every waiter in the process. Each wakes, takes the global
    /// lock, re-scans its own handles, and all but one go back to sleep. On a
    /// browser renderer with ~39 guest threads, `ntsync::Manager::wait` is
    /// simultaneously the largest block of parked time (65.6%) and the largest
    /// source of blocked mutex time. A signal must wake only the threads
    /// waiting on that object.
    ///
    /// Per-object registration is the first half. The second: a signal on an
    /// object with N waiters must not wake all N. Each of them would re-take
    /// m_lock to rescan, and N-1 would go back to sleep. Waking all N on an
    /// idle browser process (110 threads) blocks 17 threads on m_lock at once,
    /// 4.2 on average. The signaller satisfies the wait on the waiter's behalf
    /// while it holds m_lock: it consumes the object, stores the result here,
    /// and wakes only the threads it released. That is what the NT kernel's
    /// wait test does.
    struct Waiter {
        /// What a parked wait() waits on (a host address wait, not a
        /// condition variable on m_lock): kParkWaiting while the thread
        /// watches it, kParkAsleep once the thread is about to sleep on it in
        /// the kernel, kParkRecheck when woken to rescan, kParkGranted when a
        /// signaller satisfied the wait and unregistered it. Only a word that
        /// was kParkAsleep needs a system call to wake its thread. A granted
        /// waiter returns without taking m_lock -- with a condition variable
        /// every released thread had to re-take the global lock just to
        /// unregister, and those re-takes were the bulk of the lock's
        /// contention under a job system's handoffs. Storing kParkGranted is
        /// the signaller's last touch of the Waiter.
        std::atomic<std::uint32_t> park{0};
        /// Registered against its objects (only once it is about to park:
        /// a wait satisfied on its first scan never registers).
        bool            registered = false;
        /// Position in m_all_waiters, for O(1) removal.
        std::size_t     all_index = 0;
        const ObjectId* ids = nullptr;
        std::uint32_t   count = 0;
        bool            wait_all = false;
        bool            notification_only = false;
        std::uint32_t   tid = 0;
        /// watch(): bumped and woken with every wake of this waiter.
        std::atomic<std::uint32_t>* wake_word = nullptr;
        /// wait()'s alert object: a signal on it wakes this waiter without
        /// granting it anything.
        ObjectId        alert = kInvalidId;
        /// Set by a signaller under m_lock: the wait has been satisfied and
        /// its state consumed; `result` is what wait() returns.
        bool            granted = false;
        std::uint32_t   result = 0;
        /// wait_ticks_now() of the grant, set when the thread was asleep: by
        /// its own clock the wait would seem longer by the time the kernel
        /// took to start it.
        std::uint64_t   granted_ticks = 0;
        /// signaled_at of the object that released this waiter, for the
        /// VITREO_WAKE_LATENCY measurement (taken when the waiter runs).
        std::chrono::steady_clock::time_point released_at{};
    };

private:
    /// wait() without VITREO_WAIT_ATTRIB's timing.
    std::uint32_t wait_unattributed(const ObjectId* ids, std::uint32_t count, bool wait_all,
                                    std::uint32_t timeout_ms, std::uint32_t current_tid,
                                    const std::atomic<bool>* cancel_requested,
                                    std::uint64_t* blocked_ns, ObjectId alert);
    /// wait() with VITREO_WAIT_ATTRIB on: times it and records it.
    std::uint32_t wait_attributed(const ObjectId* ids, std::uint32_t count, bool wait_all,
                                  std::uint32_t timeout_ms, std::uint32_t current_tid,
                                  const std::atomic<bool>* cancel_requested,
                                  std::uint64_t* blocked_ns, ObjectId alert);
    mutable AdaptiveMutex         m_lock;
    std::function<void()>         m_host_wake;
    // Dense table keyed by monotonic ObjectId (slot 0 unused). Avoids
    // unordered_map bucket-pointer teardown/corruption windows that showed
    // up as host SIGSEGV at a near-null address inside wait().
    std::vector<std::unique_ptr<Object>> m_objects;
    /// Waiters registered per object, indexed exactly like m_objects, in
    /// registration order: that order is the release order (FIFO). Kept
    /// outside Object because Object is copied (snapshot(), and the shadow
    /// copies wait-all uses to simulate consumption); a waiter list has no
    /// meaning in a copy.
    std::vector<std::vector<Waiter*>>    m_object_waiters;
    /// Every currently parked waiter, for the paths that legitimately must
    /// wake everyone (external cancellation).
    std::vector<Waiter*>                 m_all_waiters;
    /// Threads interrupt_thread() ended. Guest thread ids are never reused.
    std::vector<std::uint32_t>           m_interrupted_tids;
    struct HostArm {
        std::uint64_t token;
        std::uint32_t tid;
        std::vector<ObjectId> ids;
    };
    /// Objects the run-loop-parked host thread(s) are waiting on, one entry
    /// per open (possibly nested) arm.
    std::vector<HostArm>                 m_host_armed;
    std::uint64_t                        m_next_host_arm = 1;
    ObjectId                      m_next_id = 1;
    /// Scratch for wait-all simulation, reused across calls (m_lock held).
    std::vector<Object>                  m_shadow;
    std::vector<Object*>                 m_scan;
    /// True while a signaller consumes on a waiter's behalf (m_lock held).
    bool                                 m_granting = false;

    std::atomic<std::uint64_t> m_c_waits{0}, m_c_wakes{0}, m_c_grants{0},
                               m_c_spurious{0}, m_c_notifies{0}, m_c_watched{0};

    // Helpers -- caller must hold m_lock.
    ObjectId      allocate_locked(std::unique_ptr<Object> obj);
    Object*       find_locked(ObjectId id);
    const Object* find_locked(ObjectId id) const;
    bool          can_satisfy_locked(const Object& o,
                                     std::uint32_t tid) const;
    /// Apply side-effects of a successful wait on a single object.
    /// Returns WAIT_OBJECT_0 or WAIT_ABANDONED_0.
    std::uint32_t consume_locked(Object& o, std::uint32_t tid);
    /// Wait-all resolution: every object satisfiable at once (duplicates
    /// accounted for), else nothing is touched. `pulsed` names an event that
    /// counts as signaled for this resolution without being consumed (a
    /// PulseEvent in flight). With `commit` the consumption is real and the
    /// return value is the wait result; without it, only the decision.
    std::optional<std::uint32_t> satisfy_all_locked(const ObjectId* ids,
                                                    std::uint32_t count,
                                                    std::uint32_t tid,
                                                    ObjectId pulsed,
                                                    bool commit);
    /// Wait-any resolution for the waiter's own scan: first satisfiable
    /// index, consumed. Returns the wait result or nullopt.
    std::optional<std::uint32_t> satisfy_any_locked(const ObjectId* ids,
                                                    std::uint32_t count,
                                                    std::uint32_t tid,
                                                    ObjectId pulsed);
    /// Try to satisfy a parked waiter now, on its behalf. On success its
    /// state is consumed, `granted`/`result` are set, and the caller wakes it.
    bool          try_grant_locked(Waiter& w, ObjectId pulsed);
    /// Release the waiters of `id` the object can satisfy, in registration
    /// order. `pulsed == id` for PulseEvent (one for auto-reset, all for
    /// manual-reset, the event itself stays clear). Caller must hold m_lock.
    /// @p signal false: a waiter consumed @p id. That can release nobody
    /// and is no signal, so it does not fire the armed host wake.
    void notify_locked(ObjectId id, ObjectId pulsed = kInvalidId,
                       bool signal = true);
    /// Wake every parked thread. Caller must hold m_lock. Reserved for
    /// state changes that are not attributable to one object.
    void notify_all_locked();
    /// Wake one waiter to rescan (or its wake word when it is a watch).
    static void wake_locked(Waiter& w);
    /// A waiter try_grant_locked() satisfied: unregister it, release it and
    /// queue its wake if it sleeps. Its last touch of @p w.
    void finish_grant_locked(Waiter& w);
    /// Holds m_lock for a call that may release waiters. The wakes those
    /// releases queued are sent once m_lock is free again: each one is a
    /// kernel call, and sending it under the lock keeps every other wait and
    /// signal of the process out for as long as it takes. The park word names
    /// an address only, so a waiter that has already returned is no problem.
    class SignalScope {
    public:
        explicit SignalScope(Manager& mgr) : m_mgr(mgr) { mgr.m_lock.lock(); }
        ~SignalScope();
        SignalScope(const SignalScope&) = delete;
        SignalScope& operator=(const SignalScope&) = delete;

    private:
        Manager& m_mgr;
    };
    /// Send the queued wakes now, m_lock held.
    void flush_wakes_locked();
    /// Park words of the waiters released since m_lock was taken.
    std::vector<std::atomic<std::uint32_t>*> m_pending_wakes;
    /// Waiters notify_locked() granted, finished after its scan.
    std::vector<Waiter*>                 m_granted_scratch;
    [[nodiscard]] bool interrupted_locked(std::uint32_t tid) const;
    /// Register / unregister a waiter against the objects it waits on.
    /// Caller must hold m_lock.
    void register_waiter_locked(Waiter& w, const ObjectId* ids,
                                std::uint32_t count);
    void unregister_waiter_locked(Waiter& w, const ObjectId* ids,
                                  std::uint32_t count);
};

/// Process-wide singleton -- initialized lazily and intentionally leaked.
/// Guest worker threads can still be inside wait() when main unwinds after
/// ExitProcess; destroying this Manager then races with find and SIGSEGVs
/// (null hash buckets). Same immortal pattern as the hostcall ring.
Manager& global();

} // namespace vitreo::ntsync
