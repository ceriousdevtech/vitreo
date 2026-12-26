// SPDX-License-Identifier: LGPL-2.1-only
// Virtual TSC: the fixed-point RDTSC scaling (VITREO_RDTSC_FAST) against the
// exact ratio and the reference ns + 128-bit-divide form, and the live clock
// against QueryPerformanceCounter's timebase.

#include <gtest/gtest.h>
#include <vitreo/virtual_tsc.hpp>

#include <chrono>
#include <cstdio>
#include <vector>

namespace vitreo {
namespace {

using u128 = unsigned __int128;

u64 exact_tsc(u64 ticks, u64 numer, u64 denom, u64 hz) {
    return static_cast<u64>(static_cast<u128>(ticks) * numer * hz /
                            (static_cast<u128>(denom) * kNsPerSecond));
}
u64 reference_tsc(u64 ticks, u64 numer, u64 denom, u64 hz) {
    const u64 ns = ticks * numer / denom;
    return static_cast<u64>(static_cast<u128>(ns) * hz / kNsPerSecond);
}

struct Case { u64 numer, denom, hz; };

TEST(VirtualTscTest, FixedPointScaleIsWithinOneTickOfTheExactRatio) {
    const Case cases[] = {
        {125, 3, 4'512'000'000ULL},  // M4 Pro: factor exactly 188
        {125, 3, 3'228'000'000ULL},
        {125, 3, 3'000'000'000ULL},  // fallback rate
        {125, 3, 4'056'000'000ULL},
        {1, 1, 3'000'000'000ULL},    // 1 GHz-style ns timebase
        {1, 1, 4'512'000'000ULL},
        {83, 2, 2'400'000'000ULL},
    };
    std::vector<u64> ticks;
    for (u64 t = 0; t < 4096; ++t) ticks.push_back(t);
    for (u64 base : {u64{1} << 20, u64{24'000'000}, u64{1} << 32,
                     u64{30'128'854'482'821}, u64{1} << 44, u64{1} << 50}) {
        for (u64 d = 0; d < 4096; d += 7) {
            ticks.push_back(base + d);
            ticks.push_back(base - 1 - d);
        }
    }
    for (u64 t = 1; t < (u64{1} << 50); t = t * 3 + 1) ticks.push_back(t);
    for (const Case& c : cases) {
        const TscScale s = make_tsc_scale(c.numer, c.denom, c.hz);
        const u64 slack = c.hz / kNsPerSecond + 2;
        for (const u64 t : ticks) {
            const u64 exact = exact_tsc(t, c.numer, c.denom, c.hz);
            const u64 fast = scale_host_ticks_to_tsc(t, s);
            ASSERT_LE(fast, exact) << t << " hz " << c.hz;
            ASSERT_LE(exact - fast, 1u) << t << " hz " << c.hz;
            const u64 ref = reference_tsc(t, c.numer, c.denom, c.hz);
            ASSERT_LE(ref, exact);
            ASSERT_LE(fast > ref ? fast - ref : ref - fast, slack) << t;
            // Monotonic: the next tick never reads lower.
            ASSERT_GE(scale_host_ticks_to_tsc(t + 1, s), fast) << t;
        }
        // Rate: one host second of ticks is hz TSC ticks (+-1).
        const u64 tps = c.denom * kNsPerSecond / c.numer;
        if (tps * c.numer == c.denom * kNsPerSecond) {
            for (const u64 t : {u64{0}, u64{12345}, u64{1} << 40}) {
                const u64 d = scale_host_ticks_to_tsc(t + tps, s) -
                              scale_host_ticks_to_tsc(t, s);
                EXPECT_LE(d > c.hz ? d - c.hz : c.hz - d, 1u) << c.hz;
            }
        }
    }
    const TscScale m4 = make_tsc_scale(125, 3, 4'512'000'000ULL);
    EXPECT_EQ(m4.whole, 188u);
    EXPECT_EQ(m4.frac, 0u);
}

// The live fast TSC sits between two QPC reads (same mach_continuous_time
// timebase), never goes backwards on a thread, and tracks the reference form.
TEST(VirtualTscTest, LiveFastTscIsMonotonicAndOnTheQpcTimebase) {
    const u64 hz = guest_tsc_hz();
    u64 last = 0;
    for (int i = 0; i < 200000; ++i) {
        const u64 q1 = virtual_qpc_ticks();
        const u64 t = virtual_tsc_ticks_fast();
        const u64 q2 = virtual_qpc_ticks();
        ASSERT_GE(t, last) << i;
        last = t;
        if (i % 1000 == 0) {
            const u64 t_qpc = static_cast<u64>(static_cast<u128>(t) * kQpcHz / hz);
            ASSERT_GE(t_qpc + 1, q1) << i;
            ASSERT_LE(t_qpc, q2 + 1) << i;
            const u64 r1 = virtual_tsc_ticks();
            const u64 f = virtual_tsc_ticks_fast();
            const u64 r2 = virtual_tsc_ticks();
            const u64 slack = hz / kNsPerSecond + 2;
            ASSERT_GE(f + slack, r1) << i;
            ASSERT_LE(f, r2 + slack) << i;
        }
    }

    constexpr int kCalls = 5'000'000;
    u64 acc = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kCalls; ++i) acc += virtual_tsc_ticks();
    const double ref_ns = std::chrono::duration<double, std::nano>(
                              std::chrono::steady_clock::now() - t0).count() / kCalls;
    t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kCalls; ++i) acc += virtual_tsc_ticks_fast();
    const double fast_ns = std::chrono::duration<double, std::nano>(
                               std::chrono::steady_clock::now() - t0).count() / kCalls;
    std::printf("[tsc-bench] reference %.2f ns/read, fast %.2f ns/read (%llu)\n",
                ref_ns, fast_ns, static_cast<unsigned long long>(acc & 1));
}

}  // namespace
}  // namespace vitreo
