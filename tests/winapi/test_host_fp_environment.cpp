// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_host_fp_environment.cpp
/// @brief Every test of this program starts in the Mac's own FP environment.
///
/// The run loop opens a HostFpEnvironmentScope around each call out of guest
/// code. Tests call the implementations directly, so one that computes with
/// guest rounding leaves its mode (FPCR.AH and NEP) installed on the thread.
/// AppKit must not run with it: its text layout then indexes out of bounds.

#include <vitreo/common.hpp>

#include "core/math/host_fenv.hpp"

#include <cfenv>

#include <gtest/gtest.h>

namespace {

class HostFpEnvironment : public ::testing::EmptyTestEventListener {
    void OnTestEnd(const ::testing::TestInfo&) override {
        (void)std::fesetenv(FE_DFL_ENV);
        vitreo::math::clear_host_fp_exceptions();
        vitreo::math::forget_host_rounding();
    }
};

[[maybe_unused]] const bool g_installed = [] {
    ::testing::UnitTest::GetInstance()->listeners().Append(new HostFpEnvironment);
    return true;
}();

#if defined(__aarch64__)
TEST(HostFpEnvironmentTest, FirstTestLeavesAGuestModeInstalled) {
    vitreo::math::apply_sse_rounding(0x1F80u | 0x6000u);
    EXPECT_NE(__builtin_arm_rsr64("fpcr"), 0u);
}

TEST(HostFpEnvironmentTest, SecondTestStartsWithoutIt) {
    EXPECT_EQ(__builtin_arm_rsr64("fpcr"), 0u);
}
#endif

}  // namespace
