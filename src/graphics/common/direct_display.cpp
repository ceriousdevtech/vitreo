// SPDX-License-Identifier: LGPL-2.1-only
/// @file direct_display.cpp
/// @brief Direct-to-display eligibility of a guest swap chain layer.

#include "graphics/common/direct_display.hpp"

namespace vitreo::graphics {

namespace {
constexpr double kTolerance = 0.5;
}  // namespace

bool direct_display_rect_covers(const DirectDisplayRect& inner,
                                const DirectDisplayRect& outer) noexcept {
    if (outer.width <= 0 || outer.height <= 0) return false;
    return inner.x <= outer.x + kTolerance && inner.y <= outer.y + kTolerance &&
           inner.x + inner.width >= outer.x + outer.width - kTolerance &&
           inner.y + inner.height >= outer.y + outer.height - kTolerance;
}

DirectDisplayBlock direct_display_block(const DirectDisplayInputs& in) noexcept {
    if (!in.enabled) return DirectDisplayBlock::Disabled;
    if (in.composition_mode) return DirectDisplayBlock::Composition;
    if (in.placement_active) return DirectDisplayBlock::Placement;
    if (!in.layer_opaque || !in.window_opaque) return DirectDisplayBlock::Translucent;
    if (!direct_display_rect_covers(in.layer_frame, in.host_bounds)) {
        return DirectDisplayBlock::Letterboxed;
    }
    if (!direct_display_rect_covers(
            in.host_in_window,
            DirectDisplayRect{0, 0, in.window_width, in.window_height})) {
        return DirectDisplayBlock::ViewNotCovering;
    }
    if (!in.window_in_fullscreen_space &&
        !direct_display_rect_covers(in.window_frame, in.screen_frame)) {
        return DirectDisplayBlock::NotFullScreen;
    }
    if (in.views_above != 0) return DirectDisplayBlock::ViewsAbove;
    if (in.layers_above != 0) return DirectDisplayBlock::LayersAbove;
    return DirectDisplayBlock::None;
}

const char* direct_display_block_name(DirectDisplayBlock block) noexcept {
    switch (block) {
        case DirectDisplayBlock::None: return "eligible";
        case DirectDisplayBlock::Disabled: return "disabled";
        case DirectDisplayBlock::Composition: return "composition";
        case DirectDisplayBlock::Placement: return "placement";
        case DirectDisplayBlock::Translucent: return "translucent";
        case DirectDisplayBlock::Letterboxed: return "letterboxed";
        case DirectDisplayBlock::ViewNotCovering: return "view-not-covering";
        case DirectDisplayBlock::NotFullScreen: return "not-fullscreen";
        case DirectDisplayBlock::ViewsAbove: return "views-above";
        case DirectDisplayBlock::LayersAbove: return "layers-above";
    }
    return "?";
}

}  // namespace vitreo::graphics
