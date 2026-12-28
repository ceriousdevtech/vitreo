// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/types.hpp>

#include <span>
#include <vector>

#ifdef __OBJC__
@class NSImage;
#endif

namespace vitreo::windowing {

struct AppIconPresentationGeometry {
    double plate_x = 0.0;
    double plate_y = 0.0;
    double plate_size = 0.0;
    double corner_radius = 0.0;
    double artwork_x = 0.0;
    double artwork_y = 0.0;
    double artwork_size = 0.0;
};

/// Calculate the neutral macOS-style plate and guest-artwork placement: the
/// 824 of 1024 tile of Apple's icon grid, and the artwork as large on it as
/// macOS 26 draws it.
[[nodiscard]] AppIconPresentationGeometry app_icon_presentation_geometry(
    double width, double height) noexcept;

/// Whether Launch Services puts an app icon that is not an Apple tile (every
/// Windows icon) on a rounded plate itself. macOS 26 does; earlier systems
/// show the bare artwork, larger than its neighbours in the Dock.
[[nodiscard]] bool system_plates_app_icons() noexcept;

/// The guest icon @p ico on its plate as an ICNS file, for the app bundle of a
/// system that does not plate it. Empty when the icon cannot be read.
[[nodiscard]] std::vector<u8> macos_presented_icon_file(std::span<const u8> ico);

#ifdef __OBJC__
/// Place guest icon artwork on a neutral macOS-style rounded-square plate.
///
/// This is for launches without a generated app bundle and for bundles on a
/// system that does not plate icons. The returned image is autoreleased and
/// the source image is not modified.
[[nodiscard]] NSImage* create_macos_presented_app_icon(NSImage* source_icon);
#endif

} // namespace vitreo::windowing
