// SPDX-License-Identifier: LGPL-2.1-only
/// @file device_lock_profile.hpp
/// @brief `[d3d11-lock]`: how long guest entries hold, and wait for, the one
///        graphics device lock DXGI and D3D11 share (DxgiManager::api_mutex).
///
/// MEASUREMENT INSTRUMENT, log-only. On unless VITREO_D3D11_LOCK_PROFILE=0.
/// Two kinds of line, both on stderr:
///
///   [d3d11-lock] t_ms=<T> held_ms=<H> method=<iface>[<slot>]
///                thread=<name or tidN> waiters_max=<W>
///     one outermost guest entry held the lock for H >= 20 ms (time inside
///     DxgiManager::ApiUnlock and D3D11Manager::PureWorkUnlock windows is not
///     counted); W is the most threads that waited for it at once meanwhile.
///     At most 20 such lines per second; the rest are counted.
///
///   [d3d11-lock] t_ms=<T> window_ms=<D> wait_ms=<S> waits=<N>
///                max_wait_ms=<M> long_holds=<L> suppressed=<X>
///     once per second with any contention: S ms in total over N contended
///     acquisitions, the longest M.
///
/// t_ms is diagnostics::present_cpu::host_mono_ms, the base every meter line
/// shares. Cost when uncontended: one try_lock and two commpage time reads
/// (mach_approximate_time, a few ms of resolution -- ample for a 20 ms
/// threshold); a contended acquisition also reads mach_absolute_time twice.
/// VITREO_D3D11_LOCK_FAMILIES=1 adds exact, per-thread hold and acquisition
/// totals for deferred scalar calls, other deferred calls, immediate
/// ExecuteCommandList, other immediate context calls, and other interfaces.

#pragma once

#include <vitreo/types.hpp>

#include "core/base/graphics_shared_switches.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace vitreo::winapi::inline graphics::device_lock_profile {

namespace detail {
// Apple QA1398: nanoseconds = ticks * numer / denom. Compare the rational
// duration before conversion; both products fit in 96 bits. This is a
// necessary condition even when the converted u64 nanoseconds would wrap.
[[nodiscard]] constexpr bool ticks_reach_ns(u64 ticks, u64 ns,
                                           u32 numer, u32 denom) noexcept {
    return static_cast<__uint128_t>(ticks) * numer >=
           static_cast<__uint128_t>(ns) * denom;
}
}  // namespace detail

/// False when VITREO_D3D11_LOCK_PROFILE is "0" (read once).
[[nodiscard]] bool enabled() noexcept;

/// Take @p mutex once, counting the wait when another thread holds it.
void lock(std::recursive_mutex& mutex) noexcept;

/// A contended acquisition of another graphics lock (a DeviceCS or a
/// ContextLane, graphics_locks.hpp) starts after its try failed / has
/// finished: counted as lock() counts one. wait_started returns the start.
[[nodiscard]] u64 wait_started() noexcept;
void wait_finished(u64 start) noexcept;

/// The calling thread just took the lock for an outermost guest entry (it
/// held it through no other entry). @p lockless: the entry took no lock that
/// excludes another thread's entries (a deferred context call, an AddRef): it
/// is counted in its family but never reported as a long hold.
void begin_hold(bool lockless = false) noexcept;
[[nodiscard]] inline bool family_enabled() noexcept {
    static const bool on =
        switches::graphics_shared::d3d11_lock_families.enabled();
    return on;
}
/// Classify the outer hold after the context's kind has been resolved.
void note_context_method(bool deferred, u32 slot) noexcept;
/// That entry is about to give its hold up; @p iface and @p slot name it.
void end_hold(const char* iface, u32 slot) noexcept;

/// The calling thread gives every hold up for a while (ApiUnlock,
/// PureWorkUnlock) / has taken them back.
void suspend() noexcept;
void resume() noexcept;

// -- Tests ----------------------------------------------------------------

/// Lines to @p out (nullptr: stderr), long-hold threshold @p long_hold_ns
/// (0: 20 ms), and the meter on regardless of the environment.
void configure_for_test(std::FILE* out, u64 long_hold_ns) noexcept;

}  // namespace vitreo::winapi::graphics::device_lock_profile
