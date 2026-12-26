// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_touch_hit_testing.cpp
/// @brief EvaluateProximityToRect / EvaluateProximityToPolygon scoring.
///        Expected values: Windows 11, tests/oracle_data/
///        wine_staples_batch2_probe64.expected ("-- EvaluateProximity").

#include "winapi/user32/input/touch_hit_testing.hpp"

#include <gtest/gtest.h>

namespace vitreo::winapi::user32::touch_hit {
namespace {

Input contact(Point p, Rect box) { return Input{p, box, box}; }

void expect(const std::optional<Evaluation>& e, u16 score, i32 x, i32 y) {
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(e->score, score);
    EXPECT_TRUE(e->point_written);
    EXPECT_EQ(e->adjusted.x, x);
    EXPECT_EQ(e->adjusted.y, y);
}

const Rect kControl{100, 100, 200, 150};

TEST(TouchHitTesting, RectMatchesWindows) {
    expect(evaluate_rect(kControl, contact({150, 125}, {140, 115, 160, 135})), 0, 150, 125);
    expect(evaluate_rect(kControl, contact({205, 125}, {190, 115, 220, 135})), 26, 199, 125);
    expect(evaluate_rect(kControl, contact({220, 125}, {210, 115, 230, 135})), 4094, 220, 125);
    expect(evaluate_rect(kControl, contact({95, 95}, {85, 90, 115, 110})), 30, 100, 100);
    expect(evaluate_rect(kControl, contact({150, 160}, {140, 140, 160, 170})), 31, 150, 149);
    expect(evaluate_rect(kControl, contact({208, 125}, {198, 115, 218, 135})), 29, 199, 125);
    expect(evaluate_rect(kControl, contact({220, 125}, {150, 115, 250, 135})), 41, 199, 125);
    expect(evaluate_rect(kControl, contact({95, 125}, {80, 115, 110, 135})), 25, 100, 125);
    expect(evaluate_rect(kControl, contact({140, 92}, {130, 80, 150, 105})), 28, 140, 100);
    expect(evaluate_rect(kControl, contact({205, 160}, {180, 140, 220, 170})), 37, 199, 149);
    expect(evaluate_rect({200, 150, 100, 100}, contact({150, 125}, {140, 115, 160, 135})), 4094, 150, 125);
    expect(evaluate_rect(kControl, contact({150, 125}, {150, 125, 150, 125})), 0, 150, 125);
    expect(evaluate_rect(kControl, contact({205, 125}, {205, 125, 205, 125})), 4094, 205, 125);
}

TEST(TouchHitTesting, RectFailuresMatchWindows) {
    // The touch point outside the non-occluded box: ERROR_BAD_ARGUMENTS.
    EXPECT_FALSE(evaluate_rect(kControl, Input{{205, 125}, {190, 115, 220, 135}, {150, 115, 160, 135}}));
    EXPECT_FALSE(evaluate_rect(kControl, Input{{150, 125}, {140, 115, 160, 135}, {0, 0, 0, 0}}));
    // A control with no area: 4095, adjustedPoint untouched.
    const auto empty = evaluate_rect({100, 100, 100, 100}, contact({150, 125}, {140, 115, 160, 135}));
    ASSERT_TRUE(empty.has_value());
    EXPECT_EQ(empty->score, 4095);
    EXPECT_FALSE(empty->point_written);
}

TEST(TouchHitTesting, PolygonMatchesWindows) {
    const std::vector<Point> tri{{100, 100}, {200, 100}, {150, 150}};
    expect(evaluate_polygon(tri, contact({150, 110}, {140, 100, 160, 120})), 0, 150, 110);
    expect(evaluate_polygon(tri, contact({150, 160}, {140, 145, 160, 175})), 30, 150, 149);
    expect(evaluate_polygon(tri, contact({300, 300}, {290, 290, 310, 310})), 4094, 300, 300);
    const std::vector<Point> sq{{100, 100}, {200, 100}, {200, 150}, {100, 150}};
    expect(evaluate_polygon(sq, contact({150, 125}, {140, 115, 160, 135})), 0, 150, 125);
    expect(evaluate_polygon(sq, contact({205, 125}, {190, 115, 220, 135})), 25, 199, 125);
    expect(evaluate_polygon(sq, contact({205, 125}, {195, 115, 215, 135})), 25, 199, 125);
    expect(evaluate_polygon(sq, contact({95, 95}, {85, 90, 115, 110})), 30, 101, 101);
}

} // namespace
} // namespace vitreo::winapi::user32::touch_hit
