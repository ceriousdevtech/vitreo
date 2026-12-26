#pragma once

/// @file touch_hit_testing.hpp
/// @brief EvaluateProximityToRect / EvaluateProximityToPolygon scoring
///        (touch_pointer_frames.cpp), exposed for the unit tests.

#include <vitreo/common.hpp>

#include <optional>
#include <vector>

namespace vitreo::winapi::inline user32::touch_hit {

struct Point { i32 x = 0, y = 0; };
struct Rect { i32 left = 0, top = 0, right = 0, bottom = 0; };
struct Input {
    Point point;
    Rect box;           ///< boundingBox
    Rect non_occluded;  ///< nonOccludedBoundingBox
};
struct Evaluation {
    u16 score = 0;
    Point adjusted;
    bool point_written = true;  ///< false: adjustedPoint is left as it was
};

/// nullopt: the call fails with ERROR_BAD_ARGUMENTS.
[[nodiscard]] std::optional<Evaluation> evaluate_rect(const Rect& control, const Input& in);
[[nodiscard]] std::optional<Evaluation> evaluate_polygon(const std::vector<Point>& polygon,
                                                         const Input& in);

} // namespace vitreo::winapi::user32::touch_hit
