// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_gpu_watch.cpp
/// @brief The command-buffer summary gpu_watch reports when the GPU hangs.

#include <gtest/gtest.h>

#include "graphics/metal/metal_gpu_watch.hpp"

#include <string>
#include <utility>

using namespace vitreo::graphics;

TEST(GpuWatch, SummaryListsPassesAndNotesInOrderWithoutImmediateRepeats) {
    gpu_watch::Summary summary;
    EXPECT_TRUE(summary.empty());
    summary.pass(2560, 1440, true);
    summary.pass(2560, 1440, true);
    summary.pass(16384, 8, false);
    summary.note("d-indirect");
    summary.note("d-indirect");  // a thousand draws, one entry
    summary.note("signal:1");
    summary.note("d-indirect");  // a later one is listed again
    summary.note(nullptr);
    summary.note("");
    EXPECT_EQ(summary.str(), "pass2560x1440 pass(no-attachment)16384x8 d-indirect signal:1 d-indirect");
    gpu_watch::Summary taken = std::move(summary);
    EXPECT_EQ(summary.str(), "");
    summary.note("next");
    EXPECT_EQ(summary.str(), "next");
    EXPECT_EQ(taken.str(), "pass2560x1440 pass(no-attachment)16384x8 d-indirect signal:1 d-indirect");
}

TEST(GpuWatch, SummaryIsBounded) {
    gpu_watch::Summary summary;
    for (int i = 0; i < 10000; ++i) summary.note(i % 2 ? "a" : "b");
    EXPECT_LE(summary.str().size(), 1024u);
}
