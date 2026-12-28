// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file moving_scene.hpp
/// @brief Test pictures drawn for any point in time, also between two frames.

#include <vitreo/common.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>

namespace vitreo::graphics::moving_scene {

/// BGRA, 8 bits each, rows without gaps.
using Pixels = std::vector<u32>;
/// A picture of this width and height at a time counted in frames.
using Scene = std::function<Pixels(u32, u32, double)>;

namespace detail {

inline double noise(i64 x, i64 y, u32 seed) {
    u64 h = static_cast<u64>(x) * 0x9E3779B97F4A7C15ull ^ static_cast<u64>(y) * 0xC2B2AE3D27D4EB4Full ^ seed;
    h = (h ^ (h >> 31)) * 0xBF58476D1CE4E5B9ull;
    h ^= h >> 29;
    return static_cast<double>(h & 0xFFFF) / 65535.0;
}

/// Random spots @p size pixels wide, soft in between.
inline double spots(double x, double y, double size, u32 seed) {
    x /= size;
    y /= size;
    const double left = std::floor(x), top = std::floor(y);
    double u = x - left, v = y - top;
    u = u * u * (3 - 2 * u);
    v = v * v * (3 - 2 * v);
    const auto at = [&](int dx, int dy) { return noise(static_cast<i64>(left) + dx, static_cast<i64>(top) + dy, seed); };
    return (at(0, 0) * (1 - u) + at(1, 0) * u) * (1 - v) + (at(0, 1) * (1 - u) + at(1, 1) * u) * v;
}

}  // namespace detail

/// Ground with large and small spots, seen from (@p x, @p y).
inline Pixels ground(u32 width, u32 height, double x, double y) {
    Pixels pixels(usize{width} * height);
    for (u32 row = 0; row < height; ++row) {
        for (u32 column = 0; column < width; ++column) {
            const double px = column + x, py = row + y;
            const double large = detail::spots(px, py, 37.0, 1), small = detail::spots(px, py, 7.0, 2);
            const auto channel = [&](double tint) {
                return static_cast<u32>(std::clamp(255.0 * (0.55 * large + 0.35 * small + tint), 0.0, 255.0));
            };
            pixels[usize{row} * width + column] =
                0xFF000000u | channel(0.08) << 16 | channel(0.04) << 8 | channel(0.0);
        }
    }
    return pixels;
}

/// Light strokes on dark ground, like writing.
inline Pixels letters(u32 width, u32 height) {
    Pixels pixels(usize{width} * height, 0xFF101010u);
    for (u32 y = 6; y + 6 < height; ++y) {
        for (u32 x = 6; x + 6 < width; ++x) {
            const bool stroke = x % 12 < 3 || ((y / 9 + x / 12) % 2 == 0 && y % 9 < 3);
            if (stroke) pixels[usize{y} * width + x] = 0xFFF0F0F0u;
        }
    }
    return pixels;
}

/// Put @p part, @p part_width wide, into @p pixels at (@p left, @p top).
inline void put(Pixels& pixels, u32 width, const Pixels& part, u32 part_width, int left, int top) {
    const auto height = static_cast<int>(pixels.size() / width);
    for (usize i = 0; i < part.size(); ++i) {
        const int x = left + static_cast<int>(i % part_width), y = top + static_cast<int>(i / part_width);
        if (x >= 0 && y >= 0 && x < static_cast<int>(width) && y < height) {
            pixels[static_cast<usize>(y) * width + static_cast<usize>(x)] = part[i];
        }
    }
}

/// Half of each.
inline Pixels mix(const Pixels& a, const Pixels& b) {
    Pixels mixed(a.size());
    for (usize i = 0; i < a.size(); ++i) {
        for (u32 shift = 0; shift < 32; shift += 8) {
            mixed[i] |= (((a[i] >> shift & 0xFF) + (b[i] >> shift & 0xFF) + 1) / 2) << shift;
        }
    }
    return mixed;
}

/// Likeness of two pictures in dB, over the colour channels: 20 is poor, over
/// 30 good, 99 the same.
inline double psnr(const Pixels& a, const Pixels& b) {
    if (a.size() != b.size() || a.empty()) return 0.0;
    double sum = 0.0;
    for (usize i = 0; i < a.size(); ++i) {
        for (u32 shift = 0; shift < 24; shift += 8) {
            const double off = static_cast<double>(a[i] >> shift & 0xFF) - static_cast<double>(b[i] >> shift & 0xFF);
            sum += off * off;
        }
    }
    const double mean = sum / (3.0 * static_cast<double>(a.size()));
    return mean < 1e-9 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mean);
}

}  // namespace vitreo::graphics::moving_scene
