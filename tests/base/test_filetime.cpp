/// @file test_filetime.cpp
/// @brief FILETIME epoch, conversions and the two "now" readers.
///
/// A FILETIME counts 100 ns intervals since 1601-01-01 UTC (Learn "FILETIME
/// structure"). Learn "Converting a time_t value to a FILETIME" converts with
/// `t * 10000000 + 116444736000000000`.

#include <gtest/gtest.h>
#include <vitreo/filetime.hpp>

#include <chrono>
#include <ratio>
#include <type_traits>

using namespace vitreo;

TEST(Filetime, UnixEpochIsTheLearnConstant) {
    EXPECT_EQ(kFiletimeUnixEpochTicks, 116444736000000000ULL);
    EXPECT_EQ(filetime_from_unix_seconds(0), 116444736000000000ULL);
    EXPECT_EQ(filetime_from_unix_seconds(1), 116444736000000000ULL + 10000000ULL);
    EXPECT_EQ(filetime_from_unix_seconds(-static_cast<i64>(kFiletimeUnixEpochSeconds)), 0ULL);
}

TEST(Filetime, ToUnixSecondsRoundsTowardNegativeInfinity) {
    EXPECT_EQ(filetime_to_unix_seconds(116444736000000000ULL), 0);
    EXPECT_EQ(filetime_to_unix_seconds(116444736000000000ULL + 9999999ULL), 0);
    EXPECT_EQ(filetime_to_unix_seconds(116444736000000000ULL - 1ULL), -1);
}

TEST(Filetime, TimespecTruncatesBelowOneTick) {
    EXPECT_EQ(filetime_from_timespec(timespec{0, 199}), 116444736000000001ULL);
    const timespec before = filetime_to_timespec(116444736000000000ULL - 1ULL);
    EXPECT_EQ(before.tv_sec, -1);
    EXPECT_EQ(before.tv_nsec, 999999900L);
}

// kernel32 and ipc process times moved from a microsecond cast times 10 to
// filetime_now_system_clock(); the two agree only while this holds.
TEST(Filetime, SystemClockReaderHasMicrosecondResolution) {
    static_assert(std::is_same_v<std::chrono::system_clock::period, std::micro>);
    EXPECT_EQ(filetime_now_system_clock() % 10ULL, 0ULL);
}

// The host's own conversion of the clock its ticks come from.
TEST(Filetime, HostTicksAreNotNanoseconds) {
    const u64 before = ::clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 100;
    const u64 ticks = filetime_from_host_ticks(::mach_absolute_time());
    const u64 after = ::clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 100;
    EXPECT_GE(ticks + 1, before);
    EXPECT_LE(ticks, after);
}

TEST(Filetime, NowReadersReadTheSameWallClock) {
    const u64 before = filetime_now_realtime();
    const u64 now = filetime_now_system_clock();
    const u64 after = filetime_now_realtime();
    EXPECT_GE(now + 10ULL, before);
    EXPECT_LE(now, after);
}
