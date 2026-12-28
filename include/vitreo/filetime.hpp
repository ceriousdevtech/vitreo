#pragma once

/// @file filetime.hpp
/// @brief The one definition of the Windows FILETIME epoch and its conversions
///        to and from host time.
///
/// A FILETIME counts 100 ns ticks since 1601-01-01 00:00:00 UTC. Host time
/// counts from 1970-01-01 00:00:00 UTC. Every layer needs the distance between
/// the two, so it lives here, below all of them, and is header-only.
///
/// The two "now" readers are separate on purpose. They read the same wall
/// clock but not at the same resolution on every host: libc++ on macOS
/// truncates `std::chrono::system_clock` to microseconds, while
/// `clock_gettime(CLOCK_REALTIME)` reports nanoseconds. A caller that moves
/// from one to the other changes the low digit a guest can observe.

#include "vitreo/types.hpp"

#include <chrono>
#include <ratio>
#include <time.h>

#include <mach/mach_time.h>

namespace vitreo {

/// FILETIME ticks (100 ns) in one second.
inline constexpr u64 kFiletimeTicksPerSecond = 10'000'000ULL;

/// Seconds from 1601-01-01 to 1970-01-01.
inline constexpr u64 kFiletimeUnixEpochSeconds = 11'644'473'600ULL;

/// 1970-01-01 00:00:00 UTC as a FILETIME: 100 ns ticks from 1601 to 1970.
inline constexpr u64 kFiletimeUnixEpochTicks = 116'444'736'000'000'000ULL;

static_assert(kFiletimeUnixEpochSeconds * kFiletimeTicksPerSecond == kFiletimeUnixEpochTicks,
              "the two spellings of the FILETIME epoch must agree");

/// Unix seconds -> FILETIME ticks. Unsigned (wrapping) arithmetic, so a time
/// before 1970 down to 1601 converts exactly and nothing is undefined.
[[nodiscard]] constexpr u64 filetime_from_unix_seconds(i64 unix_seconds) noexcept {
    return (static_cast<u64>(unix_seconds) + kFiletimeUnixEpochSeconds) * kFiletimeTicksPerSecond;
}

/// FILETIME ticks -> whole Unix seconds, rounded toward negative infinity, so
/// a FILETIME before 1970 yields the negative second that contains it.
[[nodiscard]] constexpr i64 filetime_to_unix_seconds(u64 filetime) noexcept {
    const i64 rel = static_cast<i64>(filetime) - static_cast<i64>(kFiletimeUnixEpochTicks);
    const i64 ticks = static_cast<i64>(kFiletimeTicksPerSecond);
    i64 sec = rel / ticks;
    if (rel % ticks < 0) sec -= 1;
    return sec;
}

/// POSIX timespec -> FILETIME ticks; the sub-tick remainder of `tv_nsec` is
/// truncated.
[[nodiscard]] inline u64 filetime_from_timespec(const struct timespec& ts) noexcept {
    return filetime_from_unix_seconds(static_cast<i64>(ts.tv_sec)) +
           static_cast<u64>(static_cast<i64>(ts.tv_nsec) / 100);
}

/// FILETIME ticks -> POSIX timespec. `tv_nsec` is always in [0, 1e9): a
/// FILETIME before 1970 borrows from `tv_sec`.
[[nodiscard]] inline struct timespec filetime_to_timespec(u64 filetime) noexcept {
    const i64 ticks = static_cast<i64>(kFiletimeTicksPerSecond);
    const i64 rel = static_cast<i64>(filetime) - static_cast<i64>(kFiletimeUnixEpochTicks);
    i64 sec = rel / ticks;
    i64 rem = rel % ticks;
    if (rem < 0) { rem += ticks; sec -= 1; }
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(sec);
    ts.tv_nsec = static_cast<long>(rem * 100);
    return ts;
}

/// A span of host ticks -> FILETIME ticks. mach_absolute_time counts them, and
/// so do the processor times of proc_pid_rusage and proc_pidinfo: they are not
/// nanoseconds (one is 125/3 ns on Apple silicon).
[[nodiscard]] inline u64 filetime_from_host_ticks(u64 host_ticks) noexcept {
    static const mach_timebase_info_data_t timebase = [] {
        mach_timebase_info_data_t info{};
        ::mach_timebase_info(&info);
        return info.denom != 0 ? info : mach_timebase_info_data_t{1, 1};
    }();
    return static_cast<u64>(static_cast<unsigned __int128>(host_ticks) * timebase.numer /
                            (u64{100} * timebase.denom));
}

/// Current UTC FILETIME from `clock_gettime(CLOCK_REALTIME)`: the host's full
/// 100 ns resolution.
[[nodiscard]] inline u64 filetime_now_realtime() noexcept {
    struct timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    return filetime_from_timespec(now);
}

/// Current UTC FILETIME from `std::chrono::system_clock`, in whatever
/// resolution that clock has on the host (microseconds with libc++ on macOS).
[[nodiscard]] inline u64 filetime_now_system_clock() noexcept {
    using Ticks = std::chrono::duration<i64, std::ratio<1, 10'000'000>>;
    const i64 ticks = std::chrono::duration_cast<Ticks>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
    return kFiletimeUnixEpochTicks + static_cast<u64>(ticks);
}

}  // namespace vitreo
