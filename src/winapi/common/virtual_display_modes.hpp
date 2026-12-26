// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>
#include <cmath>
#include <vector>

namespace vitreo::winapi {

struct VirtualDisplayMode {
    u32 width;
    u32 height;
};

/// The modes a @p width x @p height (device pixels) display offers. On a
/// scaled display the guest desktop is smaller than that: @p desktop_width x
/// @p desktop_height, what GetMonitorInfo reports, is a mode of its own.
/// Without it no listed size equals the monitor rectangle, and an application
/// that sizes a borderless window to a listed mode can never cover the screen.
inline std::vector<VirtualDisplayMode> virtual_display_modes(
    u32 width, u32 height, u32 desktop_width = 0, u32 desktop_height = 0) {
    static constexpr VirtualDisplayMode common[] = {
        {320, 200}, {320, 240}, {640, 400}, {640, 480},
        {800, 500}, {800, 600}, {960, 600}, {1024, 640},
        {1024, 768}, {1152, 864}, {1280, 720}, {1280, 800},
        {1280, 960}, {1280, 1024}, {1440, 900}, {1600, 900},
        {1600, 1000}, {1600, 1200}, {1680, 1050}, {1920, 1080},
        {1920, 1200}, {2560, 1440}, {2560, 1600}, {3840, 2160},
    };
    std::vector<VirtualDisplayMode> modes{{width, height}};
    const auto listed = [&modes](u32 w, u32 h) {
        for (const auto& mode : modes) {
            if (mode.width == w && mode.height == h) return true;
        }
        return false;
    };
    if (desktop_width != 0 && desktop_height != 0 && desktop_width <= width &&
        desktop_height <= height && !listed(desktop_width, desktop_height)) {
        modes.push_back({desktop_width, desktop_height});
    }
    for (const auto& mode : common) {
        if (mode.width <= width && mode.height <= height &&
            !listed(mode.width, mode.height)) {
            modes.push_back(mode);
        }
    }
    return modes;
}

/// The refresh rates each mode is listed at, ascending: 60 Hz and the display's
/// own rate (@p native_hz). Vitreo never reprograms the display, so both are
/// settable. Learn, EnumDisplaySettings and ChangeDisplaySettings: an
/// application sets a mode it found in the list, so every rate that can be set
/// has to be listed. On a 240 Hz display only 240 Hz was, and an application
/// looking for 1920x1080 at 60 Hz found no such mode.
inline std::vector<double> virtual_display_rates(double native_hz) {
    if (!(native_hz >= 1.0) || std::abs(native_hz - 60.0) < 0.5) {
        return {native_hz >= 1.0 ? native_hz : 60.0};
    }
    return native_hz < 60.0 ? std::vector<double>{native_hz, 60.0} : std::vector<double>{60.0, native_hz};
}

/// The listed rate closest to @p numerator / @p denominator; the display's own
/// when the request leaves the rate open (0/0 or an invalid rational).
inline double closest_virtual_display_rate(double native_hz, u32 numerator, u32 denominator) {
    const auto rates = virtual_display_rates(native_hz);
    const double wanted = numerator != 0 && denominator != 0 ? static_cast<double>(numerator) / denominator
                          : native_hz >= 1.0                 ? native_hz
                                                             : 60.0;
    double best = rates.front();
    for (const double rate : rates) {
        if (std::abs(rate - wanted) < std::abs(best - wanted)) best = rate;
    }
    return best;
}

inline VirtualDisplayMode closest_virtual_display_mode(
    u32 native_width, u32 native_height, u32 width, u32 height,
    u32 desktop_width = 0, u32 desktop_height = 0) {
    auto best = VirtualDisplayMode{native_width, native_height};
    if (width == 0 && height == 0) return best;
    const auto distance = [width, height](VirtualDisplayMode mode) {
        const u64 dx = mode.width > width ? mode.width - width : width - mode.width;
        const u64 dy = mode.height > height ? mode.height - height : height - mode.height;
        return static_cast<long double>(dx) * dx +
               static_cast<long double>(dy) * dy;
    };
    for (const auto mode : virtual_display_modes(native_width, native_height,
                                                 desktop_width, desktop_height)) {
        if (distance(mode) < distance(best)) best = mode;
    }
    return best;
}

} // namespace vitreo::winapi
