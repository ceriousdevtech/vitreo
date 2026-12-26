#pragma once

/// @file virtual_tsc.hpp
/// @brief One monotonic host clock behind both RDTSC and
///        QueryPerformanceCounter.
///
/// Windows 7-era guests treat QPC as the TSC: they call
/// QueryPerformanceFrequency once and then read either QPC or RDTSC. Those two
/// surfaces must therefore stay in a fixed, stable relationship. Host
/// mach_absolute_time ticks at 24 MHz on Apple Silicon, so exposing raw host
/// ticks in one surface and nanoseconds in the other makes elapsed time look
/// ~40x too large. Everything here is derived from `virtual_monotonic_ns()` so
/// that cannot happen.
///
/// They must share a timebase; they must not share a *rate*. Real Windows
/// reports QPF = 10 MHz while the TSC ticks in the GHz range, and matching
/// those separately is a compatibility requirement rather than cosmetics:
///
///   - A QPC delta at the old 1 GHz rate crossed INT32_MAX after ~2.1 seconds.
///     A 32-bit guest that stores a QPC delta, or an intermediate product such
///     as `delta * 1000`, in a 32-bit integer overflowed under Vitreo where it
///     never would on Windows. The wrapped value becomes a huge or negative
///     elapsed time. At 10 MHz that same delta takes ~214 seconds, matching
///     real hardware.
///   - A 1 GHz TSC also contradicted the GHz-class CPU Vitreo advertises.
///
/// The TSC rate is the host's real core clock: the highest clock of its
/// fastest core class (the P-core maximum on Apple silicon, 4512 MHz on an M4
/// Pro). Apple cores have no fixed base clock, so this is the nominal rate a
/// TSC would tick at. CPUID leaves 0x15/0x16 and the Windows processor clock
/// surfaces report this same rate.

#include "vitreo/types.hpp"

#include <mach/mach_time.h>

namespace vitreo {

/// QueryPerformanceFrequency, matching what modern Windows reports.
inline constexpr u64 kQpcHz = 10'000'000ULL;

/// Host core clock in Hz from the host hardware profile (platform layer), or
/// 0 when the host does not expose one.
[[nodiscard]] u64 host_max_core_hz_for_tsc() noexcept;

/// Guest TSC rate when the host exposes no core clock.
inline constexpr u64 kFallbackGuestTscHz = 3'000'000'000ULL;

/// Guest TSC rate: the host's core clock, fixed for the life of the process
/// so RDTSC-against-QPC calibration converges.
[[nodiscard]] inline u64 guest_tsc_hz() noexcept {
    static const u64 hz = [] {
        const u64 host = host_max_core_hz_for_tsc();
        return host != 0 ? host : kFallbackGuestTscHz;
    }();
    return hz;
}

inline constexpr u64 kNsPerSecond = 1'000'000'000ULL;

/// Host mach timebase (ticks -> ns is numer/denom), read once.
[[nodiscard]] inline const mach_timebase_info_data_t& host_timebase() noexcept {
    static const mach_timebase_info_data_t info = []() {
        mach_timebase_info_data_t i{};
        mach_timebase_info(&i);
        if (i.numer == 0 || i.denom == 0) i = {1, 1};
        return i;
    }();
    return info;
}

/// The single monotonic source. Every guest-visible high-resolution clock is
/// a scaling of this, so they cannot drift apart. Use mach_continuous_time so
/// QPC advances across host sleep the same way GetTickCount does (Learn).
[[nodiscard]] inline u64 virtual_monotonic_ns() noexcept {
    const mach_timebase_info_data_t& info = host_timebase();
    const u64 ticks = mach_continuous_time();
    return ticks * static_cast<u64>(info.numer) / static_cast<u64>(info.denom);
}

/// QueryPerformanceCounter, in kQpcHz units.
[[nodiscard]] inline u64 virtual_qpc_ticks() noexcept {
    static_assert(kNsPerSecond % kQpcHz == 0,
                  "QPC period must divide a nanosecond count exactly");
    return virtual_monotonic_ns() / (kNsPerSecond / kQpcHz);
}

/// RDTSC/RDTSCP, in guest_tsc_hz() units. The 128-bit intermediate keeps the
/// scaling exact for any uptime the host can reach. This is the reference
/// (VITREO_RDTSC_FAST=0) form; it costs a library 128-bit divide per read.
[[nodiscard]] inline u64 virtual_tsc_ticks() noexcept {
    const auto scaled = static_cast<unsigned __int128>(virtual_monotonic_ns()) *
                        guest_tsc_hz();
    return static_cast<u64>(scaled / kNsPerSecond);
}

/// Host ticks -> guest TSC ticks as a fixed-point factor: whole + frac/2^64,
/// the ratio tsc_hz * numer / (denom * 1e9) rounded down to 2^-64.
struct TscScale {
    u64 whole = 0;
    u64 frac = 0;
};

[[nodiscard]] constexpr TscScale make_tsc_scale(u64 numer, u64 denom,
                                                u64 tsc_hz) noexcept {
    using u128 = unsigned __int128;
    const u128 num = static_cast<u128>(tsc_hz) * numer;
    const u128 den = static_cast<u128>(denom) * kNsPerSecond;
    // rem < den, and den < 2^64 for any real timebase (denom is a small
    // integer), so rem << 64 fits in 128 bits.
    const u128 rem = num % den;
    return TscScale{static_cast<u64>(num / den),
                    static_cast<u64>((rem << 64) / den)};
}

/// floor(ticks * ratio) within one tick: whole * ticks is exact and the
/// fraction is a single 64x64->128 multiply. Monotonic in `ticks` (both terms
/// are non-decreasing), so per-thread RDTSC never goes backwards.
[[nodiscard]] constexpr u64 scale_host_ticks_to_tsc(u64 ticks,
                                                    const TscScale& s) noexcept {
    return ticks * s.whole +
           static_cast<u64>((static_cast<unsigned __int128>(ticks) * s.frac) >> 64);
}

[[nodiscard]] inline const TscScale& host_tsc_scale() noexcept {
    static const TscScale scale = make_tsc_scale(
        host_timebase().numer, host_timebase().denom, guest_tsc_hz());
    return scale;
}

/// RDTSC/RDTSCP on the same clock as virtual_tsc_ticks (mach_continuous_time,
/// so QPC and the TSC stay one timebase across host sleep) at the same rate,
/// scaled straight from host ticks with no divide. Differs from
/// virtual_tsc_ticks() by less than tsc_hz/1e9 + 1 ticks (that one floors to
/// whole nanoseconds first). On a 24 MHz timebase with a 4512 MHz TSC the
/// factor is exactly 188.
[[nodiscard]] inline u64 virtual_tsc_ticks_fast() noexcept {
    const TscScale& s = host_tsc_scale();
    return scale_host_ticks_to_tsc(mach_continuous_time(), s);
}

}  // namespace vitreo
