/// @file test_frame_limit.cpp
/// @brief graphics::frame_release_time, the user's frame rate limit.

#include <gtest/gtest.h>
#include "graphics/common/frame_limit.hpp"

using namespace vitreo;
using namespace vitreo::graphics;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

class FrameLimitTest : public ::testing::Test {
protected:
    void TearDown() override { set_frame_rate_limit(0); }
    // Every test's chains are its own: the pace of a chain outlives a test.
    static u64 new_chain() {
        static u64 next = 0x1000;
        return next += 0x10;
    }
    const Clock::time_point start = Clock::now();
};

TEST_F(FrameLimitTest, NoLimitNeverHoldsAFrame) {
    const u64 chain = new_chain();
    for (int i = 0; i < 4; ++i) {
        EXPECT_FALSE(frame_release_time(chain, start).has_value());
    }
}

TEST_F(FrameLimitTest, AFastProgramGetsOneFramePerPeriod) {
    set_frame_rate_limit(50);
    const u64 chain = new_chain();
    EXPECT_FALSE(frame_release_time(chain, start).has_value());
    // Each frame is ready 5 ms after the one before was let go, the wait
    // ending 1 ms late: the times stay 20 ms apart.
    Clock::time_point now = start + 5ms;
    for (int i = 1; i <= 10; ++i) {
        const auto release = frame_release_time(chain, now);
        ASSERT_TRUE(release.has_value());
        EXPECT_EQ(*release, start + i * 20ms);
        now = *release + 6ms;
    }
}

TEST_F(FrameLimitTest, ASlowProgramIsNotHeld) {
    set_frame_rate_limit(50);
    const u64 chain = new_chain();
    for (int i = 0; i < 5; ++i) {
        EXPECT_FALSE(frame_release_time(chain, start + i * 30ms).has_value());
    }
}

TEST_F(FrameLimitTest, APauseIsMadeUpByAQuarterFrameOnly) {
    set_frame_rate_limit(50);
    const u64 chain = new_chain();
    (void)frame_release_time(chain, start);
    const Clock::time_point late = start + 500ms;
    EXPECT_FALSE(frame_release_time(chain, late).has_value());
    const auto next = frame_release_time(chain, late + 5ms);
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(*next, late + 15ms);
    const auto after = frame_release_time(chain, *next + 5ms);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(*after, *next + 20ms);
}

// Two windows of one program each get the whole rate.
TEST_F(FrameLimitTest, EachChainHasItsOwnPace) {
    set_frame_rate_limit(50);
    const u64 first = new_chain();
    const u64 second = new_chain();
    (void)frame_release_time(first, start);
    (void)frame_release_time(second, start + 10ms);
    EXPECT_EQ(frame_release_time(first, start + 11ms), start + 20ms);
    EXPECT_EQ(frame_release_time(second, start + 12ms), start + 30ms);
}

}  // namespace
