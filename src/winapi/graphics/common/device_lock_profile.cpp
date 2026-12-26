// SPDX-License-Identifier: LGPL-2.1-only
/// @file device_lock_profile.cpp
/// @brief `[d3d11-lock]` (device_lock_profile.hpp).

#include "winapi/graphics/common/device_lock_profile.hpp"
#include "winapi/graphics/common/winapi_graphics_common_switches.hpp"

#include <vitreo/common.hpp>
#include <vitreo/ab_cycle.hpp>
#include <vitreo/present_cpu.hpp>

#include <mach/mach_time.h>

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline graphics::device_lock_profile {

namespace {

constexpr u64 kDefaultLongHoldNs = 20'000'000;
constexpr u64 kWindowNs = 1'000'000'000;
constexpr u32 kLinesPerWindow = 20;

std::atomic<bool> g_forced{false};
std::atomic<std::FILE*> g_out{nullptr};
std::atomic<u64> g_long_hold_ns{kDefaultLongHoldNs};

/// Threads blocked in lock() now, and the most at once since the current
/// holder took the lock.
std::atomic<u32> g_waiters{0};
std::atomic<u32> g_waiters_peak{0};

std::atomic<u64> g_window_start{0};  // mach ticks; 0 until the first event
std::atomic<u64> g_wait_ns{0};
std::atomic<u64> g_waits{0};
std::atomic<u64> g_max_wait_ns{0};
std::atomic<u64> g_long_holds{0};
std::atomic<u64> g_suppressed{0};
std::atomic<u32> g_lines{0};

enum class Family : usize {
    DeferredScalar, DeferredIndirect, DeferredMap, DeferredOther,
    Execute, ImmediateOther, Other, Count,
};

constexpr std::array<const char*, static_cast<usize>(Family::Count)>
    kFamilyNames{"deferred_scalar", "deferred_indirect", "deferred_map",
                 "deferred_other", "execute", "immediate_other", "other"};

struct ThreadHold {
    bool active{false};
    bool suspended{false};
    bool lockless{false};
    u64 start{0};
    u64 held{0};
    Family family{Family::Other};
    u32 context_slot{0};
    u64 wait_ticks{0};
    u64 waits{0};
};
thread_local ThreadHold t_hold;

// Only populated with family attribution enabled, and only while an unlock
// scope is open. A guest callback may acquire the lock during that scope.
thread_local std::vector<ThreadHold> t_suspended_holds;
thread_local u64 t_acquisition_wait{0};

struct FamilyTotals {
    u64 calls{0};
    u64 hold_ticks{0};
    u64 waits{0};
    u64 wait_ticks{0};
};
thread_local std::array<FamilyTotals, static_cast<usize>(Family::Count)>
    t_families{};
thread_local u64 t_family_start{0};

[[nodiscard]] u64 hold_clock() noexcept {
    return family_enabled() ? mach_absolute_time() : mach_approximate_time();
}

void take_acquisition_wait() noexcept {
    const u64 waited = std::exchange(t_acquisition_wait, 0);
    if (waited == 0 || !t_hold.active) return;
    t_hold.wait_ticks += waited;
    ++t_hold.waits;
}

[[nodiscard]] const mach_timebase_info_data_t& timebase() noexcept {
    static const mach_timebase_info_data_t info = [] {
        mach_timebase_info_data_t tb{};
        (void)mach_timebase_info(&tb);
        if (tb.numer == 0 || tb.denom == 0) tb = {1, 1};
        return tb;
    }();
    return info;
}

[[nodiscard]] u64 ticks_to_ns(u64 ticks) noexcept {
    const auto& tb = timebase();
    return static_cast<u64>(static_cast<__uint128_t>(ticks) * tb.numer /
                            tb.denom);
}

[[nodiscard]] std::FILE* out() noexcept {
    std::FILE* file = g_out.load(std::memory_order_relaxed);
    return file != nullptr ? file : stderr;
}

void note_family_hold(const char* iface, u32 slot, u64 now, u64 held) noexcept {
    Family family = t_hold.family;
    if (t_hold.context_slot != slot || iface == nullptr ||
        std::strcmp(iface, "ID3D11DeviceContext") != 0) {
        family = Family::Other;
    }
    auto& totals = t_families[static_cast<usize>(family)];
    ++totals.calls;
    totals.hold_ticks += held;
    totals.waits += t_hold.waits;
    totals.wait_ticks += t_hold.wait_ticks;
    if (t_family_start == 0) t_family_start = now;
    const auto& tb = timebase();
    if (!detail::ticks_reach_ns(now - t_family_start, kWindowNs,
                               tb.numer, tb.denom)) {
        return;
    }
    const unsigned tid = g_vitreo_trace_tid;
    const auto ms = [](u64 ticks) { return ticks_to_ns(ticks) / 1e6; };
    char row[1024];
    const int header = std::snprintf(
        row, sizeof(row), "[d3d11-lock-family] t_ms=%.1f tid=%u window_ms=%.1f",
        diagnostics::present_cpu::host_mono_ms(), tid, ms(now - t_family_start));
    usize length = header > 0 ? static_cast<usize>(header) : sizeof(row);
    for (usize i = 0; i < kFamilyNames.size() && length < sizeof(row); ++i) {
        const auto& data = t_families[i];
        const int appended = std::snprintf(
            row + length, sizeof(row) - length, " %s=%llu/%.3f/%llu/%.3f",
            kFamilyNames[i], static_cast<unsigned long long>(data.calls),
            ms(data.hold_ticks), static_cast<unsigned long long>(data.waits),
            ms(data.wait_ticks));
        if (appended < 0) break;
        length += static_cast<usize>(appended);
    }
    std::fprintf(out(), "%s\n", row);
    t_families = {};
    t_family_start = now;
}

void store_max(std::atomic<u64>& slot, u64 value) noexcept {
    u64 seen = slot.load(std::memory_order_relaxed);
    while (value > seen &&
           !slot.compare_exchange_weak(seen, value,
                                       std::memory_order_relaxed)) {
    }
}

void store_max(std::atomic<u32>& slot, u32 value) noexcept {
    u32 seen = slot.load(std::memory_order_relaxed);
    while (value > seen &&
           !slot.compare_exchange_weak(seen, value,
                                       std::memory_order_relaxed)) {
    }
}

/// Close the one-second window when it has run out: whichever thread gets
/// there first prints it (when there was anything to say) and opens the next.
void maybe_close_window(u64 now_ticks) noexcept {
    u64 start = g_window_start.load(std::memory_order_relaxed);
    if (start == 0) {
        (void)g_window_start.compare_exchange_strong(
            start, now_ticks, std::memory_order_relaxed);
        return;
    }
    if (now_ticks < start) return;
    const auto& tb = timebase();
    if (!detail::ticks_reach_ns(now_ticks - start, kWindowNs,
                               tb.numer, tb.denom)) return;
    const u64 elapsed_ns = ticks_to_ns(now_ticks - start);
    if (elapsed_ns < kWindowNs) return;
    if (!g_window_start.compare_exchange_strong(start, now_ticks,
                                                std::memory_order_relaxed)) {
        return;
    }
    const u64 wait_ns = g_wait_ns.exchange(0, std::memory_order_relaxed);
    const u64 waits = g_waits.exchange(0, std::memory_order_relaxed);
    const u64 max_wait = g_max_wait_ns.exchange(0, std::memory_order_relaxed);
    const u64 long_holds = g_long_holds.exchange(0, std::memory_order_relaxed);
    const u64 suppressed = g_suppressed.exchange(0, std::memory_order_relaxed);
    g_lines.store(0, std::memory_order_relaxed);
    if (wait_ns == 0 && long_holds == 0) return;
    std::fprintf(out(),
                 "[d3d11-lock] t_ms=%.1f window_ms=%.0f wait_ms=%.1f "
                 "waits=%llu max_wait_ms=%.1f long_holds=%llu "
                 "suppressed=%llu\n",
                 diagnostics::present_cpu::host_mono_ms(),
                 static_cast<double>(elapsed_ns) / 1e6,
                 static_cast<double>(wait_ns) / 1e6,
                 static_cast<unsigned long long>(waits),
                 static_cast<double>(max_wait) / 1e6,
                 static_cast<unsigned long long>(long_holds),
                 static_cast<unsigned long long>(suppressed));
}

}  // namespace

namespace {
void finish_wait(u64 start, bool profile, bool families) noexcept;
}  // namespace

bool enabled() noexcept {
    const bool from_env =
        switches::winapi_graphics_common::d3d11_lock_profile.enabled();
    return from_env || g_forced.load(std::memory_order_relaxed);
}

void lock(std::recursive_mutex& mutex) noexcept {
    if (mutex.try_lock()) return;
    const bool profile = enabled();
    const bool families = family_enabled();
    const u64 start = profile || families ? mach_absolute_time() : 0;
    if (profile) {
        store_max(g_waiters_peak,
                  g_waiters.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    // Opt-in measurement: short graphics entries can complete before a
    // waiter parks. Bound the retry time so a long hold still blocks.
    static const bool retry =
        switches::winapi_graphics_common::graphics_lock_retry.enabled();
    bool acquired = false;
    if (retry) {
        thread_local diagnostics::AbCycleSampler sampler;
        if (!diagnostics::ab_cycle_off_sampled(sampler, "graphics-lock-retry")) {
            constexpr u64 kRetryNs = 2'000;
            const auto& tb = timebase();
            const u64 retry_start = profile || families ? start : mach_absolute_time();
            do {
#if defined(__aarch64__)
                __builtin_arm_yield();
#elif defined(__x86_64__)
                __builtin_ia32_pause();
#endif
                acquired = mutex.try_lock();
            } while (!acquired && !detail::ticks_reach_ns(
                         mach_absolute_time() - retry_start, kRetryNs,
                         tb.numer, tb.denom));
        }
    }
    if (!acquired) mutex.lock();
    finish_wait(start, profile, families);
}

u64 wait_started() noexcept {
    const bool profile = enabled();
    const bool families = family_enabled();
    if (!profile && !families) return 0;
    if (profile) {
        store_max(g_waiters_peak,
                  g_waiters.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    return mach_absolute_time();
}

void wait_finished(u64 start) noexcept {
    if (start == 0) return;
    finish_wait(start, enabled(), family_enabled());
}

namespace {
void finish_wait(u64 start, bool profile, bool families) noexcept {
    const u64 t1 = profile || families ? mach_absolute_time() : 0;
    if (families) t_acquisition_wait += t1 - start;
    if (!profile) return;
    g_waiters.fetch_sub(1, std::memory_order_relaxed);
    const u64 waited = ticks_to_ns(t1 - start);
    g_wait_ns.fetch_add(waited, std::memory_order_relaxed);
    g_waits.fetch_add(1, std::memory_order_relaxed);
    store_max(g_max_wait_ns, waited);
    maybe_close_window(t1);
}
}  // namespace

void begin_hold(bool lockless) noexcept {
    const bool profile = enabled();
    const bool families = family_enabled();
    if (!profile && !families) return;
    t_hold = ThreadHold{true, false, lockless, hold_clock()};
    if (families) take_acquisition_wait();
    if (profile) {
        g_waiters_peak.store(g_waiters.load(std::memory_order_relaxed),
                             std::memory_order_relaxed);
    }
}

void note_context_method(bool deferred, u32 slot) noexcept {
    if (!t_hold.active || t_hold.family != Family::Other) {
        return;
    }
    t_hold.context_slot = slot;
    if (!deferred) {
        t_hold.family = slot == 58 ? Family::Execute : Family::ImmediateOther;
        return;
    }
    switch (slot) {
    case 12:  // DrawIndexed
    case 13:  // Draw
    case 20:  // DrawIndexedInstanced
    case 21:  // DrawInstanced
    case 38:  // DrawAuto
    case 41:  // Dispatch
        t_hold.family = Family::DeferredScalar;
        break;
    case 39:  // DrawIndexedInstancedIndirect
    case 40:  // DrawInstancedIndirect
    case 42:  // DispatchIndirect
        t_hold.family = Family::DeferredIndirect;
        break;
    case 14:  // Map
    case 15:  // Unmap
        t_hold.family = Family::DeferredMap;
        break;
    default:
        t_hold.family = Family::DeferredOther;
        break;
    }
}

void end_hold(const char* iface, u32 slot) noexcept {
    if (!t_hold.active) return;
    const u64 now = hold_clock();
    const u64 held_ticks =
        t_hold.held + (t_hold.suspended ? 0 : now - t_hold.start);
    t_hold.active = false;
    if (family_enabled()) note_family_hold(iface, slot, now, held_ticks);
    if (!enabled()) return;
    const u64 long_hold_ns = g_long_hold_ns.load(std::memory_order_relaxed);
    const auto& tb = timebase();
    // Most entries are far below the reporting threshold. Avoid two 128-bit
    // divisions per entry (here and the window check); convert only events
    // that can actually be reported. Keep the original converted comparison
    // as well, including its u64 behavior at extreme timer values.
    const u64 held_ns =
        detail::ticks_reach_ns(held_ticks, long_hold_ns, tb.numer, tb.denom)
            ? ticks_to_ns(held_ticks) : 0;
    if (held_ns >= long_hold_ns && !t_hold.lockless) {
        g_long_holds.fetch_add(1, std::memory_order_relaxed);
        if (g_lines.fetch_add(1, std::memory_order_relaxed) <
            kLinesPerWindow) {
            const unsigned tid = g_vitreo_trace_tid;
            char name[64];
            if (!diagnostics::present_cpu::thread_name(tid, name,
                                                       sizeof(name)) ||
                name[0] == '\0') {
                std::snprintf(name, sizeof(name), "tid%u", tid);
            }
            std::fprintf(out(),
                         "[d3d11-lock] t_ms=%.1f held_ms=%.1f "
                         "method=%s[%u] thread=%s waiters_max=%u\n",
                         diagnostics::present_cpu::host_mono_ms(),
                         static_cast<double>(held_ns) / 1e6,
                         iface != nullptr ? iface : "?", slot, name,
                         g_waiters_peak.load(std::memory_order_relaxed));
        } else {
            g_suppressed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    maybe_close_window(now);
}

void suspend() noexcept {
    if (family_enabled()) {
        if (t_hold.active) t_hold.held += hold_clock() - t_hold.start;
        t_suspended_holds.push_back(t_hold);
        t_hold = {};
        return;
    }
    if (!t_hold.active || t_hold.suspended) return;
    t_hold.held += mach_approximate_time() - t_hold.start;
    t_hold.suspended = true;
}

void resume() noexcept {
    if (family_enabled()) {
        if (t_suspended_holds.empty()) return;
        t_hold = t_suspended_holds.back();
        t_suspended_holds.pop_back();
        take_acquisition_wait();
        if (t_hold.active) t_hold.start = hold_clock();
        return;
    }
    if (!t_hold.active || !t_hold.suspended) return;
    t_hold.start = mach_approximate_time();
    t_hold.suspended = false;
}

void configure_for_test(std::FILE* file, u64 long_hold_ns) noexcept {
    g_out.store(file, std::memory_order_relaxed);
    g_long_hold_ns.store(long_hold_ns != 0 ? long_hold_ns
                                           : kDefaultLongHoldNs,
                         std::memory_order_relaxed);
    g_forced.store(true, std::memory_order_relaxed);
}

}  // namespace vitreo::winapi::graphics::device_lock_profile
