// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file direct_display.hpp
/// @brief When a guest swap chain's CAMetalLayer can be scanned out
///        direct-to-display, the decision without AppKit.
///
/// Apple ("Managing your game window for Metal in macOS"): the drawable goes
/// direct-to-display when the app runs in full screen with an opaque
/// CAMetalLayer of RGB content on Apple silicon; the display hardware then
/// scales it, so the drawable need not match the panel. Measured by others
/// on current macOS (athei/mtld3d #1123, #1230): WindowServer composites as
/// soon as a layer *above* the Metal layer paints anything of its own -- the
/// window frame's background colour, an ancestor's background or contents --
/// or when the Metal layer does not cover the screen (letterboxing). Sibling
/// layers below it, displaySyncEnabled and (8-bit) framebufferOnly did not
/// matter there.
///
/// Vitreo's tree is frame view (window background) > content view (plate
/// colour) > VtrMetalView (black host layer) > CAMetalLayer, so a full-screen
/// game was always composited. This model says when the tree may be cleaned;
/// MetalSwapchain does the cleaning (VITREO_DIRECT_DISPLAY).

#include <cstdint>

namespace vitreo::graphics {

struct DirectDisplayRect {
    double x{0};
    double y{0};
    double width{0};
    double height{0};
};

/// The first reason a layer is not eligible; None means eligible.
enum class DirectDisplayBlock : std::uint8_t {
    None,
    Disabled,          ///< VITREO_DIRECT_DISPLAY=0
    Composition,       ///< a DirectComposition layer (one of several)
    Placement,         ///< presents into a sub-rectangle of the client
    Translucent,       ///< the layer or the window is not opaque
    Letterboxed,       ///< the layer does not cover its host view
    ViewNotCovering,   ///< the host view does not cover the window
    NotFullScreen,     ///< the window covers no screen (and is in no Space)
    ViewsAbove,        ///< a visible view sits above the Metal view
    LayersAbove,       ///< a visible sibling layer sits above the Metal layer
};

struct DirectDisplayInputs {
    bool enabled{true};
    bool composition_mode{false};
    bool placement_active{false};
    bool layer_opaque{false};
    bool window_opaque{false};
    /// The CAMetalLayer frame, in its host view's bounds space.
    DirectDisplayRect layer_frame;
    DirectDisplayRect host_bounds;
    /// The host view's frame in window coordinates and the window frame size.
    DirectDisplayRect host_in_window;
    double window_width{0};
    double window_height{0};
    /// The window frame and its screen frame, screen coordinates.
    DirectDisplayRect window_frame;
    DirectDisplayRect screen_frame;
    /// AppKit full screen (NSWindowStyleMaskFullScreen): the window owns a
    /// Space even while the frame animates.
    bool window_in_fullscreen_space{false};
    /// Visible views above the Metal view (later siblings, and its own
    /// subviews) that intersect it.
    std::uint32_t views_above{0};
    /// Visible sibling layers above the CAMetalLayer in the host layer.
    std::uint32_t layers_above{0};
};

/// `inner` covers `outer`, within half a point.
[[nodiscard]] bool direct_display_rect_covers(const DirectDisplayRect& inner,
                                              const DirectDisplayRect& outer) noexcept;

[[nodiscard]] DirectDisplayBlock direct_display_block(
    const DirectDisplayInputs& inputs) noexcept;

[[nodiscard]] const char* direct_display_block_name(DirectDisplayBlock block) noexcept;

}  // namespace vitreo::graphics
