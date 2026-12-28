/// @file sync.cpp
/// @brief Implementation of synchronization primitives (THREAD-002)

#include "sync.hpp"
#include "vitreo/filetime.hpp"
#include "sync_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/ntdll_switches.hpp"
#include "graphics/common/perf_diag.hpp"
#include "winapi/common/timer_resolution.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "core/sync/ntsync.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "ipc/named_sync.hpp"

#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>
#include <unistd.h>
#include <vector>

namespace vitreo::winapi::inline ntdll {

// Which guest code is doing the sleeping. The load is paced by ~7,300 Sleep(10)
// calls, so the loop that issues them is the loop that decides how long the
// load takes -- and the only way to see it is the return address, since the
// sleep itself carries no identity.
namespace {
struct SleepCallers {
    bool on = std::getenv("VITREO_SLEEP_CALLERS") != nullptr;
    std::mutex mu;
    std::unordered_map<u32, std::pair<u64, u64>> by_ret;  // ret -> {count, ms}
    u64 n = 0;
    void add(u32 ret, u32 ms) {
        std::lock_guard<std::mutex> lk(mu);
        auto& e = by_ret[ret];
        ++e.first;
        e.second += ms;
        if ((++n % 2000) != 0) return;
        std::vector<std::pair<u32, std::pair<u64, u64>>> rows(by_ret.begin(),
                                                              by_ret.end());
        std::sort(rows.begin(), rows.end(),
                  [](const auto& a, const auto& b) {
                      return a.second.second > b.second.second;
                  });
        std::fprintf(stderr, "[sleep-callers] after %llu sleeps:\n",
                     (unsigned long long)n);
        for (usize i = 0; i < rows.size() && i < 8; ++i) {
            std::fprintf(stderr,
                "[sleep-callers]   ret=0x%08x n=%-7llu total=%7.2fs avg=%.1fms\n",
                rows[i].first,
                (unsigned long long)rows[i].second.first,
                rows[i].second.second / 1000.0,
                static_cast<double>(rows[i].second.second) /
                    static_cast<double>(rows[i].second.first));
        }
    }
};
SleepCallers g_sleep_callers;
} // namespace

// Same accounting as record_fast_sleep in thunk_fast_path.cpp, for the path
// native32 actually takes. Having it on both sides makes Vitreo-on-Intel and
// Vitreo-on-ARM directly comparable -- one engine, one guest, two numbers --
// using native Windows.
// `concurrent` is the count of threads inside Sleep at once: that, not CPU, is
// what says whether the guest's tick loop is running wide or single-file.
namespace {
struct SleepStats {
    bool on = std::getenv("VITREO_SLEEP_STATS") != nullptr;
    std::mutex mu;
    u64 n = 0, total_ns = 0;
    std::unordered_map<u32, u64> requested;
    std::atomic<int> in_sleep{0};
    std::atomic<int> max_in_sleep{0};
    std::chrono::steady_clock::time_point first{};
    void enter() {
        const int now = in_sleep.fetch_add(1) + 1;
        int prev = max_in_sleep.load();
        while (now > prev && !max_in_sleep.compare_exchange_weak(prev, now)) {}
    }
    void leave(u32 ms, u64 actual_ns) {
        in_sleep.fetch_sub(1);
        std::lock_guard<std::mutex> lk(mu);
        if (n == 0) first = std::chrono::steady_clock::now();
        ++n;
        total_ns += actual_ns;
        ++requested[ms];
        if ((n % 1000) != 0) return;
        const double wall =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - first).count() / 1000.0;
        std::vector<std::pair<u32, u64>> rows(requested.begin(),
                                              requested.end());
        std::sort(rows.begin(), rows.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        std::fprintf(stderr,
            "[sleep-stats] n=%llu total=%.2fs wall=%.2fs concurrent=%.2f "
            "peak=%d  top:",
            (unsigned long long)n, static_cast<double>(total_ns) / 1e9, wall,
            wall > 0 ? static_cast<double>(total_ns) / 1e9 / wall : 0.0,
            max_in_sleep.load());
        for (usize i = 0; i < rows.size() && i < 5; ++i) {
            std::fprintf(stderr, " %ums x%llu", rows[i].first,
                         (unsigned long long)rows[i].second);
        }
        std::fprintf(stderr, "\n");
    }
};
SleepStats g_sleep_stats;
} // namespace

void impl_Sleep(Marshaler& m, SyncManager& mgr) {
    ThreadManager::refresh_current_thread_scheduling();
    u32 milliseconds = static_cast<u32>(m.arg(0));
    const auto stats_t0 = g_sleep_stats.on ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
    if (g_sleep_stats.on) g_sleep_stats.enter();
    struct StatsGuard {
        bool on; u32 ms; std::chrono::steady_clock::time_point t0;
        ~StatsGuard() {
            if (!on) return;
            g_sleep_stats.leave(ms, static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0).count()));
        }
    } stats_guard{g_sleep_stats.on, milliseconds, stats_t0};
    if (g_sleep_callers.on) {
        g_sleep_callers.add(static_cast<u32>(m.guest_return_address()),
                            milliseconds);
    }
    if (perf::enabled()) {
        // Overshoot, not duration: a Sleep(1) that takes 1 ms is correct and a
        // Sleep(1) that takes 9 ms is a frame-pacing bug. Recording the excess
        // over the request is what makes those two distinguishable in the
        // histogram rather than both landing in the same bucket.
        perf::count(perf::Counter::sleep_calls);
        if (milliseconds == 0) perf::count(perf::Counter::sleep_zero);
        const auto start = perf::now();
        mgr.sleep(milliseconds);
        const u64 actual_ns = perf::since(start);
        const u64 requested_ns = static_cast<u64>(milliseconds) * 1'000'000ULL;
        perf::record(perf::Hist::sleep_overshoot,
                     actual_ns > requested_ns ? actual_ns - requested_ns : 0);
        diagnostics::phase_add_sleep_wall(actual_ns);
        return;
    }
    auto t0 = std::chrono::steady_clock::now();
    mgr.sleep(milliseconds);
    auto t1 = std::chrono::steady_clock::now();
    const u64 ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    diagnostics::phase_add_sleep_wall(ns);
    log_long_wait("Sleep", 0, milliseconds, ns,
                  make_sync_trace_context(m, "Sleep", false).caller);
    if (g_wait_profile.enabled || diagnostics::perf_window_active()) {
        if (g_wait_profile.enabled) {
            g_wait_profile.sleep_count.fetch_add(1, std::memory_order_relaxed);
            g_wait_profile.sleep_total_ns.fetch_add(ns, std::memory_order_relaxed);
            if (milliseconds == 0) g_wait_profile.sleep_zero_count.fetch_add(1, std::memory_order_relaxed);
        }
        diagnostics::perf_add_wait(diagnostics::PerfWaitKind::Sleep, ns);
    }
}

void impl_SleepEx(Marshaler& m, SyncManager& mgr) {
    ThreadManager::refresh_current_thread_scheduling();
    if (g_sleep_callers.on) {
        g_sleep_callers.add(static_cast<u32>(m.guest_return_address()),
                            static_cast<u32>(m.arg(0)));
    }
    // DWORD SleepEx(DWORD dwMilliseconds, BOOL bAlertable)
    // Learn: returns WAIT_IO_COMPLETION when alertable and APCs/I/O completions
    // run; otherwise 0 when the timeout elapses.
    const u32 milliseconds = static_cast<u32>(m.arg(0));
    const bool alertable = m.arg(1) != 0;
    const auto sleep_t0 = std::chrono::steady_clock::now();
    const auto finish_sleep = [&]() {
        const auto sleep_t1 = std::chrono::steady_clock::now();
        diagnostics::phase_add_sleep_wall(static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(sleep_t1 -
                                                                sleep_t0)
                .count()));
    };

    if (alertable && mgr.try_drain_alertable_apcs()) {
        finish_sleep();
        m.set_return(static_cast<u64>(WAIT_IO_COMPLETION));
        return;
    }

    if (!alertable) {
        mgr.sleep(milliseconds);
        finish_sleep();
        m.set_return(0);
        return;
    }

    // Windows ends an alertable wait as soon as an APC is queued. Wait on the
    // APC notification instead of polling: the slice below is now only an upper
    // bound on how long an *un-notified* wakeup can take, not the granularity
    // at which completions are discovered. Sampling the generation before the
    // first drain closes the race where an APC lands between the check and the
    // wait.
    // alertable_sleep is woken by note_apc_queued under the same mutex it
    // waits on, so nothing is discovered by re-checking: sleep the whole
    // remaining time in one park (bounded to keep the u32 arithmetic in range).
    const bool infinite = milliseconds == INFINITE_WAIT;
    u32 remaining = milliseconds;
    constexpr u32 kSliceMs = 3'600'000u;
    u64 apc_generation = mgr.apc_generation();
    for (;;) {
        if (mgr.try_drain_alertable_apcs()) {
            finish_sleep();
            m.set_return(static_cast<u64>(WAIT_IO_COMPLETION));
            return;
        }
        const u32 slice = infinite ? kSliceMs
                                   : (remaining < kSliceMs ? remaining : kSliceMs);
        if (mgr.alertable_sleep(slice, apc_generation)) {
            continue;   // an APC was queued -- re-check without burning the slice
        }
        if (!infinite) {
            if (remaining <= slice) {
                finish_sleep();
                m.set_return(0);
                return;
            }
            remaining -= slice;
        }
    }
}

// =============================================================================
// Waitable Timers -- modeled as events (manual- or auto-reset).
//
// CreateWaitableTimer{W,ExW} returns an event-backed handle.  SetWaitableTimer
// {,Ex} reads the LARGE_INTEGER due time (negative = relative, in 100ns
// units; positive = absolute FILETIME) and schedules a detached host thread
// that sleeps then SetEvent and, when requested, queues PTIMERAPCROUTINE on
// the thread that called SetWaitableTimer. lPeriod > 0 repeats until
// CancelWaitableTimer or a new SetWaitableTimer.
// =============================================================================
namespace {
// Convert a guest LARGE_INTEGER (signed 64-bit, 100-ns units) into a host
// duration. Negative = relative; positive = absolute FILETIME (epoch 1601).
// Returns std::chrono::milliseconds; clamped to >=0.
std::chrono::milliseconds parse_due_time(int64_t due_100ns) {
    if (due_100ns < 0) {
        // Relative -- magnitude is 100-ns intervals.
        int64_t ns = -due_100ns * 100;
        if (ns < 0) ns = 0;
        // A timer never signals before its due time; round up.
        return std::chrono::ceil<std::chrono::milliseconds>(
            std::chrono::nanoseconds(ns));
    }
    // Absolute FILETIME: 100-ns ticks since 1601-01-01 UTC. Compute relative.
    const int64_t now_100ns = static_cast<int64_t>(filetime_now_system_clock());
    int64_t delta = due_100ns - now_100ns;
    if (delta < 0) delta = 0;
    return std::chrono::ceil<std::chrono::milliseconds>(
        std::chrono::nanoseconds(delta * 100));
}

u64 utc_filetime_now() {
    return filetime_now_system_clock();
}

// Order measured by s4_timer_apc_probe (Windows 11, x86 and x64, 100/100):
// the PTIMERAPCROUTINE is already pending whenever a wait on the timer
// returns, yet the issuer's own alertable wait on the timer returns
// WAIT_OBJECT_0, not WAIT_IO_COMPLETION. So: queue the APC without waking,
// signal the timer, then wake alertable waits. Signalling first let a waiter
// observe the timer with no APC queued yet.
void fire_waitable_timer(SyncManager& mgr, Handle h, u32 issuer_tid,
                         GuestAddr pfn, GuestAddr arg) {
    ThreadManager* threads =
        (pfn != 0 && issuer_tid != 0) ? mgr.thread_manager() : nullptr;
    bool queued = false;
    if (threads) {
        const u64 ft = utc_filetime_now();
        queued = threads->queue_apc3_for_thread_quiet(
            issuer_tid, pfn, arg, static_cast<u32>(ft),
            static_cast<u32>(ft >> 32));
    }
    (void)mgr.signal_waitable_timer(h);
    if (queued) threads->notify_apc_queued(issuer_tid);
}
} // namespace

u64 SyncManager::bump_waitable_timer_generation(Handle h) {
    u64 gen;
    {
        std::lock_guard lock(m_waitable_timer_mutex);
        gen = ++m_waitable_timer_gen[h];
    }
    // Retire any worker still parked on the previous arm immediately, rather
    // than leaving it asleep until its own deadline.
    m_waitable_timer_cv.notify_all();
    return gen;
}

u64 SyncManager::waitable_timer_generation(Handle h) const {
    std::lock_guard lock(m_waitable_timer_mutex);
    const auto it = m_waitable_timer_gen.find(h);
    return it == m_waitable_timer_gen.end() ? 0 : it->second;
}

bool SyncManager::waitable_timer_sleep(Handle h, u64 gen,
                                       std::chrono::milliseconds d) const {
    std::unique_lock lock(m_waitable_timer_mutex);
    auto current = [this, h]() -> u64 {
        const auto it = m_waitable_timer_gen.find(h);
        return it == m_waitable_timer_gen.end() ? 0 : it->second;
    };
    // wait_for returns on notify, timeout, or spuriously; the predicate makes
    // all three cases correct. Shutdown also releases every parked worker.
    const bool superseded = m_waitable_timer_cv.wait_for(
        lock, d, [&]() {
            return current() != gen ||
                   m_shutdown.load(std::memory_order_acquire);
        });
    return !superseded;
}

void impl_CreateWaitableTimerW(Marshaler& m, SyncManager& mgr) {
    (void)m.arg_ptr(0); // lpTimerAttributes
    bool manual_reset = m.arg(1) != 0;
    GuestAddr name_ptr = m.arg_ptr(2);
    std::string name;
    if (name_ptr != 0) {
        auto r = m.read_wide_string(name_ptr);
        if (r.is_ok()) name = r.value();
    }
    Handle h = mgr.create_event(
        manual_reset, /*initial=*/false, name, /*inheritable=*/false,
        make_sync_trace_context(
            m, "CreateWaitableTimerW", mgr.causal_trace_enabled()),
        /*waitable_timer=*/true);
    VITREO_TRACE("[sync] CreateWaitableTimerW(manual=%d, name=\"%s\") -> 0x%x\n",
                 manual_reset, name.c_str(), h);
    m.set_return(static_cast<u64>(h));
}

void impl_CreateWaitableTimerA(Marshaler& m, SyncManager& mgr) {
    (void)m.arg_ptr(0); // lpTimerAttributes
    bool manual_reset = m.arg(1) != 0;
    GuestAddr name_ptr = m.arg_ptr(2);
    std::string name;
    if (name_ptr != 0) {
        auto r = m.read_ansi_string(name_ptr);
        if (r.is_ok()) name = r.value();
    }
    Handle h = mgr.create_event(
        manual_reset, /*initial=*/false, name, /*inheritable=*/false,
        make_sync_trace_context(
            m, "CreateWaitableTimerA", mgr.causal_trace_enabled()),
        /*waitable_timer=*/true);
    VITREO_TRACE("[sync] CreateWaitableTimerA(manual=%d, name=\"%s\") -> 0x%x\n",
                 manual_reset, name.c_str(), h);
    m.set_return(static_cast<u64>(h));
}

/// CREATE_WAITABLE_TIMER_HIGH_RESOLUTION: 1.6 ms for a 1 ms timer where every
/// other wait takes 15.8 (tools/oracle_probe/hidden_timer_probe.c, "requests
/// ignored").
constexpr u32 kHighResolutionTimer = 0x2;

// HANDLE CreateWaitableTimerExA(LPSECURITY_ATTRIBUTES, LPCSTR lpTimerName,
//     DWORD dwFlags, DWORD dwDesiredAccess) -- 16.
// Learn: dwFlags CREATE_WAITABLE_TIMER_MANUAL_RESET (1) and
// CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (2). Measured on Windows 11
// (wine_staples_payload_probe "-- kernel32", x86 and x64): another dwFlags
// bit -> NULL / ERROR_INVALID_PARAMETER; a backslash in the name (no
// namespace prefix) -> ERROR_PATH_NOT_FOUND; the rest is the named-object
// contract CreateWaitableTimerA has (a new object clears the last error, an
// existing timer reports ERROR_ALREADY_EXISTS, another object type's name
// ERROR_INVALID_HANDLE).
void impl_CreateWaitableTimerExA(Marshaler& m, SyncManager& mgr) {
    (void)m.arg_ptr(0);
    const GuestAddr name_ptr = m.arg_ptr(1);
    const u32 flags = static_cast<u32>(m.arg(2));
    (void)m.arg(3);
    if ((flags & ~0x3u) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    std::string name;
    if (name_ptr != 0) {
        auto r = m.read_ansi_string(name_ptr);
        if (r.is_ok()) name = r.value();
    }
    const auto slash = name.find('\\');
    if (slash != std::string::npos && name.rfind("Global\\", 0) != 0 && name.rfind("Local\\", 0) != 0 &&
        name.rfind("Session\\", 0) != 0) {
        set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        m.set_return(0);
        return;
    }
    Handle h = mgr.create_event(
        (flags & 0x1u) != 0, /*initial=*/false, name, /*inheritable=*/false,
        make_sync_trace_context(m, "CreateWaitableTimerExA", mgr.causal_trace_enabled()),
        /*waitable_timer=*/true);
    if ((flags & kHighResolutionTimer) != 0) mgr.set_high_resolution_timer(h);
    m.set_return(static_cast<u64>(h));
}

void impl_CreateWaitableTimerExW(Marshaler& m, SyncManager& mgr) {
    (void)m.arg_ptr(0); // lpTimerAttributes
    GuestAddr name_ptr = m.arg_ptr(1);
    u32 flags = static_cast<u32>(m.arg(2)); // CREATE_WAITABLE_TIMER_MANUAL_RESET=1
    (void)m.arg(3); // dwDesiredAccess
    bool manual_reset = (flags & 0x1u) != 0;
    std::string name;
    if (name_ptr != 0) {
        auto r = m.read_wide_string(name_ptr);
        if (r.is_ok()) name = r.value();
    }
    Handle h = mgr.create_event(
        manual_reset, /*initial=*/false, name, /*inheritable=*/false,
        make_sync_trace_context(
            m, "CreateWaitableTimerExW", mgr.causal_trace_enabled()),
        /*waitable_timer=*/true);
    if ((flags & kHighResolutionTimer) != 0) mgr.set_high_resolution_timer(h);
    VITREO_TRACE("[sync] CreateWaitableTimerExW(name=\"%s\", flags=0x%x) -> 0x%x\n",
                 name.c_str(), flags, h);
    m.set_return(static_cast<u64>(h));
}

SyncManager::~SyncManager() { stop_waitable_timer_service();release_event_handles(); }

void SyncManager::arm_waitable_timer(Handle h, u64 gen,
                                     std::chrono::milliseconds delay,
                                     i32 period_ms, GuestAddr pfn,
                                     GuestAddr arg, u32 issuer_tid) {
    const bool on_time = is_high_resolution_timer(h);
    {
        std::lock_guard lock(m_waitable_timer_mutex);
        if (!m_waitable_timer_thread_started) {
            m_waitable_timer_thread_started = true;
            m_waitable_timer_thread =
                std::thread([this]() { waitable_timer_service(); });
        }
        const auto due = std::chrono::steady_clock::now() + delay;
        m_waitable_timer_queue.emplace(
            on_time ? due : end_on_timer_tick(due),
            WaitableTimerArm{h, gen, period_ms, pfn, arg, issuer_tid, on_time});
    }
    // Wake the service: this arm may be earlier than the deadline it is
    // currently sleeping to.
    m_waitable_timer_cv.notify_all();
}

void SyncManager::waitable_timer_service() {
    std::vector<WaitableTimerArm> due;
    std::unique_lock lock(m_waitable_timer_mutex);
    for (;;) {
        if (m_waitable_timer_stop ||
            m_shutdown.load(std::memory_order_acquire)) {
            return;
        }
        if (m_waitable_timer_queue.empty()) {
            m_waitable_timer_cv.wait(lock);
            continue;
        }
        const auto next = m_waitable_timer_queue.begin()->first;
        if (std::chrono::steady_clock::now() < next) {
            // A new, earlier arm or a shutdown wakes this early; both are
            // handled by re-testing at the top.
            m_waitable_timer_cv.wait_on_time(lock, next);
            continue;
        }
        // Collect everything due, dropping arms a later SetWaitableTimer or
        // CancelWaitableTimer superseded (same generation test the per-arm
        // sleeper used).
        due.clear();
        const auto now = std::chrono::steady_clock::now();
        while (!m_waitable_timer_queue.empty() &&
               m_waitable_timer_queue.begin()->first <= now) {
            auto it = m_waitable_timer_queue.begin();
            WaitableTimerArm arm = it->second;
            m_waitable_timer_queue.erase(it);
            const auto gen_it = m_waitable_timer_gen.find(arm.h);
            const u64 current = gen_it == m_waitable_timer_gen.end()
                                    ? 0
                                    : gen_it->second;
            if (current != arm.gen) continue;  // superseded -- drop it
            due.push_back(arm);
            if (arm.period_ms > 0) {
                const auto again = now + std::chrono::milliseconds(arm.period_ms);
                m_waitable_timer_queue.emplace(
                    arm.on_time ? again : end_on_timer_tick(again), arm);
            }
        }
        // fire_waitable_timer signals an event and queues an APC; it runs no
        // guest code, so it is safe from this thread. Drop the lock first:
        // set_event takes other locks and a waiter may re-arm from its APC.
        lock.unlock();
        for (const WaitableTimerArm& arm : due) {
            fire_waitable_timer(*this, arm.h, arm.issuer_tid, arm.pfn,
                                arm.arg);
        }
        lock.lock();
    }
}

void SyncManager::stop_waitable_timer_service() {
    {
        std::lock_guard lock(m_waitable_timer_mutex);
        m_waitable_timer_stop = true;
        m_waitable_timer_queue.clear();
    }
    m_waitable_timer_cv.notify_all();
    if (m_waitable_timer_thread.joinable()) m_waitable_timer_thread.join();
}

static void schedule_timer_signal(SyncManager& mgr, Handle h,
                                  std::chrono::milliseconds delay,
                                  int32_t period_ms, GuestAddr pfn,
                                  GuestAddr arg, u32 issuer_tid) {
    // Learn SetWaitableTimer: a new set cancels the previous period and any
    // pending PTIMERAPCROUTINE. CancelWaitableTimer uses the same generation.
    const u64 gen = mgr.bump_waitable_timer_generation(h);

    if (delay.count() <= 0) {
        // Fire immediately on the calling thread -- matches the previous
        // behaviour and avoids a queue round trip for due=0 pacing loops.
        fire_waitable_timer(mgr, h, issuer_tid, pfn, arg);
        if (period_ms > 0) {
            mgr.arm_waitable_timer(h, gen,
                                   std::chrono::milliseconds(period_ms),
                                   period_ms, pfn, arg, issuer_tid);
        }
        return;
    }
    mgr.arm_waitable_timer(h, gen, delay, period_ms, pfn, arg, issuer_tid);
}

static bool set_waitable_timer_common(Marshaler& m, SyncManager& mgr,
                                      const char* api, Handle h,
                                      GuestAddr due_ptr, int32_t period,
                                      GuestAddr pfn, GuestAddr arg) {
    if (period < 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return false;
    }
    int64_t due_100ns = 0;
    if (due_ptr != 0) {
        auto r = m.memory().read_u64(due_ptr);
        if (r.is_ok()) due_100ns = static_cast<int64_t>(r.value());
    }
    auto delay = parse_due_time(due_100ns);
    const u32 issuer_tid = ThreadManager::get_current_thread_id_static();
    VITREO_TRACE("[sync] %s(0x%x, due=%lld 100ns, period=%d, pfn=0x%llx) "
                 "delay=%lldms tid=%u\n",
                 api, h, (long long)due_100ns, period,
                 static_cast<unsigned long long>(pfn),
                 (long long)delay.count(), issuer_tid);
    const bool log_wait_kinds_on = switches::ntdll::log_wait_kinds.enabled();
    if (log_wait_kinds_on) {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 40) {
            std::fprintf(stderr,
                         "[timer-diag] %s h=0x%x due=%lld period=%d pfn=0x%llx "
                         "delay=%lldms tid=%u\n",
                         api, h, (long long)due_100ns, period,
                         static_cast<unsigned long long>(pfn),
                         (long long)delay.count(), issuer_tid);
        }
    }
    if (!mgr.reset_waitable_timer(
            h, make_sync_trace_context(m, api, mgr.causal_trace_enabled()))) {
        m.set_return(0);
        return false;
    }
    schedule_timer_signal(mgr, h, delay, period, pfn, arg, issuer_tid);
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1u);
    return true;
}

void impl_SetWaitableTimer(Marshaler& m, SyncManager& mgr) {
    const Handle h = static_cast<Handle>(m.arg(0));
    const GuestAddr due_ptr = m.arg_ptr(1);
    const int32_t period = static_cast<int32_t>(m.arg(2));
    const GuestAddr pfn = m.arg_ptr(3);
    const GuestAddr arg = m.arg_ptr(4);
    (void)m.arg(5); // fResume
    (void)set_waitable_timer_common(m, mgr, "SetWaitableTimer", h, due_ptr,
                                    period, pfn, arg);
}

void impl_SetWaitableTimerEx(Marshaler& m, SyncManager& mgr) {
    const Handle h = static_cast<Handle>(m.arg(0));
    const GuestAddr due_ptr = m.arg_ptr(1);
    const int32_t period = static_cast<int32_t>(m.arg(2));
    const GuestAddr pfn = m.arg_ptr(3);
    const GuestAddr arg = m.arg_ptr(4);
    (void)m.arg_ptr(5); // WakeContext
    (void)m.arg(6);     // TolerableDelay
    (void)set_waitable_timer_common(m, mgr, "SetWaitableTimerEx", h, due_ptr,
                                    period, pfn, arg);
}

void impl_CancelWaitableTimer(Marshaler& m, SyncManager& mgr) {
    // Learn CancelWaitableTimer: sets the timer inactive and cancels pending
    // APCs; it does not change the timer's signaled state.
    Handle h = static_cast<Handle>(m.arg(0));
    if (!mgr.is_waitable_timer(h)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    (void)mgr.bump_waitable_timer_generation(h);
    VITREO_TRACE("[sync] CancelWaitableTimer(0x%x) -> 1\n", h);
    m.set_return(1u);
}

} // namespace vitreo::winapi::ntdll
