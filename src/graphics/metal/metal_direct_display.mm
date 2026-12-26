// SPDX-License-Identifier: LGPL-2.1-only
/// @file metal_direct_display.mm
/// @brief Clears the background colours above a full-screen swap chain layer
///        while it is direct-to-display eligible, and puts them back after.
///
/// The tree above a guest swap chain layer is
///   NSThemeFrame layer   (window backgroundColor; AppKit, content not opaque)
///   VtrContentView layer (unpainted plate colour, apply_composition_host_appearance)
///   VtrMetalView layer   (black host plate, MetalSwapchain)
///   CAMetalLayer
/// Each background is a layer above the Metal layer that paints, which keeps
/// WindowServer compositing (athei/mtld3d #1123 reproduces it natively).
/// While the Metal layer covers a full-screen window there is nothing for
/// those plates to show, so they are cleared; the window stays opaque, which
/// keeps hit-testing on the window rectangle rather than pixel alpha.

#include "graphics/metal/metal_direct_display.hpp"

#include "graphics/metal/graphics_metal_switches.hpp"

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>

#include <chrono>
#include <cstdio>
#include <cstring>

namespace vitreo::graphics {

namespace {

/// Classes of the views found above the Metal view by the last
/// direct_display_inputs (main thread only), for the diag line.
char g_views_above_names[256] = {};

DirectDisplayRect to_rect(NSRect r) {
    return DirectDisplayRect{r.origin.x, r.origin.y, r.size.width, r.size.height};
}

bool view_visible(NSView* v) {
    return v != nil && !v.hidden && v.alphaValue > 0.0 && !NSIsEmptyRect(v.frame);
}

bool color_paints(CGColorRef color) {
    return color != nullptr && CGColorGetAlpha(color) > 0.0;
}

/// Whether `layer` or a visible sublayer puts pixels on screen. Core Animation
/// composites only for layers that paint (athei/mtld3d #1123: an empty
/// ancestor layer between the frame and the Metal layer was harmless).
bool layer_paints(CALayer* layer, int depth = 0) {
    if (layer == nil || layer.hidden || layer.opacity <= 0.0f ||
        CGRectIsEmpty(layer.bounds)) {
        return false;
    }
    if (layer.contents != nil || color_paints(layer.backgroundColor) ||
        (layer.borderWidth > 0.0 && color_paints(layer.borderColor)) ||
        (layer.shadowOpacity > 0.0f && color_paints(layer.shadowColor)) ||
        [layer isKindOfClass:[CAMetalLayer class]] ||
        [layer isKindOfClass:[CAShapeLayer class]] ||
        [layer isKindOfClass:[CATextLayer class]] ||
        [layer isKindOfClass:[CAGradientLayer class]]) {
        return true;
    }
    if (depth >= 16) return true;  // deep trees: assume they draw
    for (CALayer* sub in layer.sublayers) {
        if (layer_paints(sub, depth + 1)) return true;
    }
    return false;
}

/// Whether `view` (with its subviews) draws over what is below it: its layer
/// tree paints, or it is a drawRect: view (whose backing store AppKit fills
/// on display, so a layer that has not displayed yet still counts).
bool view_paints(NSView* view, int depth = 0) {
    if (!view_visible(view)) return false;
    static IMP base_draw = [NSView instanceMethodForSelector:@selector(drawRect:)];
    if ([[view class] instanceMethodForSelector:@selector(drawRect:)] != base_draw &&
        !view.wantsUpdateLayer) {
        return true;
    }
    CALayer* layer = view.layer;
    if (layer == nil) return depth >= 16;
    // Only this view's own layer properties; subviews are walked as views
    // (their layers are this layer's sublayers too, so walking sublayers
    // that belong to views would double-visit).
    if (layer.contents != nil || color_paints(layer.backgroundColor) ||
        (layer.borderWidth > 0.0 && color_paints(layer.borderColor)) ||
        (layer.shadowOpacity > 0.0f && color_paints(layer.shadowColor)) ||
        [layer isKindOfClass:[CAMetalLayer class]]) {
        return true;
    }
    NSMutableSet* view_layers = [NSMutableSet set];
    for (NSView* sub in view.subviews) {
        if (sub.layer != nil) [view_layers addObject:sub.layer];
    }
    for (CALayer* sub in layer.sublayers) {
        if (![view_layers containsObject:sub] && layer_paints(sub)) return true;
    }
    if (depth >= 16) return true;
    for (NSView* sub in view.subviews) {
        if (view_paints(sub, depth + 1)) return true;
    }
    return false;
}

void note_view(NSView* v, char* names, size_t size) {
    if (names == nullptr || size == 0) return;
    const size_t used = std::strlen(names);
    if (used + 2 >= size) return;
    std::snprintf(names + used, size - used, "%s%s%s", used ? "," : "",
                  NSStringFromClass([v class]).UTF8String,
                  view_paints(v) ? "" : "(no-paint)");
}

/// Visible views that paint above `view` inside its window: later siblings of
/// it and of each ancestor up to the content view, and its own subviews.
/// Non-painting ones (an empty layer-hosting plate, an input/tracking view)
/// are listed in `names` but not counted.
u32 count_views_above(NSView* view, char* names = nullptr, size_t size = 0) {
    u32 count = 0;
    for (NSView* sub in view.subviews) {
        if (!view_visible(sub)) continue;
        note_view(sub, names, size);
        if (view_paints(sub)) ++count;
    }
    NSView* content = view.window.contentView;
    NSView* node = view;
    while (node != nil && node != content) {
        NSView* parent = node.superview;
        if (parent == nil) break;
        const NSRect node_in_parent = node.frame;
        bool after = false;
        for (NSView* sibling in parent.subviews) {
            if (sibling == node) {
                after = true;
                continue;
            }
            if (!after || !view_visible(sibling)) continue;
            if (!NSIntersectsRect(sibling.frame, node_in_parent)) continue;
            note_view(sibling, names, size);
            if (view_paints(sibling)) ++count;
        }
        node = parent;
    }
    return count;
}

u32 count_layers_above(CALayer* layer) {
    CALayer* host = layer.superlayer;
    if (host == nil) return 0;
    u32 count = 0;
    bool after = false;
    for (CALayer* sub in host.sublayers) {
        if (sub == layer) {
            after = true;
            continue;
        }
        if (after && CGRectIntersectsRect(sub.frame, layer.frame) &&
            layer_paints(sub)) {
            ++count;
        }
    }
    return count;
}

bool color_is_clear(CGColorRef color) {
    return color == nullptr || CGColorGetAlpha(color) == 0.0;
}

void retain_cg(void*& slot, CGColorRef color) {
    if (slot != nullptr) CGColorRelease(static_cast<CGColorRef>(slot));
    slot = color != nullptr ? const_cast<void*>(static_cast<const void*>(CGColorRetain(color)))
                            : nullptr;
}

void release_cg(void*& slot) {
    if (slot != nullptr) CGColorRelease(static_cast<CGColorRef>(slot));
    slot = nullptr;
}

/// Clear `layer`'s background, remembering a painted one in `slot`.
void clear_background(CALayer* layer, void*& slot) {
    if (layer == nil) return;
    if (!color_is_clear(layer.backgroundColor)) {
        retain_cg(slot, layer.backgroundColor);
        layer.backgroundColor = nil;
    }
}

/// Restore what clear_background took, unless someone painted it since.
void restore_background(CALayer* layer, void*& slot) {
    if (layer != nil && slot != nullptr && color_is_clear(layer.backgroundColor)) {
        layer.backgroundColor = static_cast<CGColorRef>(slot);
    }
    release_cg(slot);
}

u64 now_ns() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

/// Core Animation's own answer (private; 0 = direct-to-display). Diagnostics
/// only: the HUD and athei/mtld3d #1123 agree with it.
bool compositing_status(CAMetalLayer* layer, u64& status) {
    SEL sel = NSSelectorFromString(@"displayCompositingInternalStatus");
    if (![layer respondsToSelector:sel]) return false;
    status = reinterpret_cast<unsigned long long (*)(id, SEL)>(objc_msgSend)(layer, sel);
    return true;
}

void apply(DirectDisplayTree& tree, NSWindow* win, NSView* view, CALayer* host) {
    tree.window = (__bridge void*)win;
    // The frame view's layer carries the window background (AppKit puts it
    // there because the content view is not opaque); clearing the window's
    // colour keeps AppKit from painting it back.
    NSColor* background = win.backgroundColor;
    if (background != nil && background.alphaComponent > 0.0) {
        if (tree.window_background != nullptr) {
            CFRelease(tree.window_background);
        }
        tree.window_background = (__bridge_retained void*)background;
        win.backgroundColor = [NSColor clearColor];
    }
    NSView* content = win.contentView;
    clear_background(content.superview.layer, tree.frame_background);
    if (content != view) clear_background(content.layer, tree.content_background);
    clear_background(host, tree.host_background);
    tree.applied = true;
}

void restore(DirectDisplayTree& tree, NSWindow* win, NSView* view, CALayer* host) {
    if (!tree.applied) return;
    NSWindow* same = (win != nil && (__bridge void*)win == tree.window) ? win : nil;
    NSView* content = same.contentView;
    restore_background(host, tree.host_background);
    if (content != view) {
        restore_background(content.layer, tree.content_background);
    } else {
        release_cg(tree.content_background);
    }
    restore_background(content.superview.layer, tree.frame_background);
    if (tree.window_background != nullptr) {
        NSColor* background = (__bridge_transfer NSColor*)tree.window_background;
        tree.window_background = nullptr;
        if (same != nil && same.backgroundColor.alphaComponent == 0.0) {
            same.backgroundColor = background;
        }
    }
    tree.window = nullptr;
    tree.applied = false;
}

}  // namespace

DirectDisplayInputs direct_display_inputs(void* layer_ref, bool composition_mode,
                                          bool placement_active) {
    DirectDisplayInputs in{};
    in.enabled = switches::graphics_metal::direct_display.enabled();
    in.composition_mode = composition_mode;
    in.placement_active = placement_active;
    CAMetalLayer* layer = (__bridge CAMetalLayer*)layer_ref;
    CALayer* host = layer.superlayer;
    NSView* view = [host.delegate isKindOfClass:[NSView class]] ? (NSView*)host.delegate : nil;
    NSWindow* win = view.window;
    in.layer_opaque = layer.opaque;
    if (layer == nil || view == nil || win == nil) return in;
    in.window_opaque = win.opaque;
    in.layer_frame = to_rect(layer.frame);
    in.host_bounds = to_rect(view.bounds);
    in.host_in_window = to_rect([view convertRect:view.bounds toView:nil]);
    in.window_width = win.frame.size.width;
    in.window_height = win.frame.size.height;
    in.window_frame = to_rect(win.frame);
    NSScreen* screen = win.screen;
    if (screen != nil) in.screen_frame = to_rect(screen.frame);
    in.window_in_fullscreen_space =
        (win.styleMask & NSWindowStyleMaskFullScreen) != 0;
    g_views_above_names[0] = '\0';
    in.views_above = count_views_above(view, g_views_above_names,
                                       sizeof(g_views_above_names));
    in.layers_above = count_layers_above(layer);
    return in;
}

void direct_display_update(DirectDisplayTree& tree, void* layer_ref,
                           bool composition_mode, bool placement_active) {
    CAMetalLayer* layer = (__bridge CAMetalLayer*)layer_ref;
    if (layer == nil) return;
    const DirectDisplayInputs in =
        direct_display_inputs(layer_ref, composition_mode, placement_active);
    const DirectDisplayBlock block = direct_display_block(in);
    CALayer* host = layer.superlayer;
    NSView* view = [host.delegate isKindOfClass:[NSView class]] ? (NSView*)host.delegate : nil;
    NSWindow* win = view.window;
    if (tree.applied && (__bridge void*)win != tree.window) {
        restore(tree, nil, view, host);
    }
    if (block == DirectDisplayBlock::None && win != nil) {
        // Idempotent: also re-clears a plate a style change painted back.
        apply(tree, win, view, host);
    } else {
        restore(tree, win, view, host);
    }

    const bool diag = switches::graphics_metal::direct_display_diag.enabled();
    if (diag && (block != tree.last_block || !tree.logged_once)) {
        std::fprintf(stderr,
                     "[direct-display] layer=%p %s layer=%.0fx%.0f window=%.0fx%.0f "
                     "screen=%.0fx%.0f space=%d views_above=%u layers_above=%u "
                     "above=[%s]\n",
                     layer_ref, direct_display_block_name(block),
                     in.layer_frame.width, in.layer_frame.height, in.window_width,
                     in.window_height, in.screen_frame.width, in.screen_frame.height,
                     in.window_in_fullscreen_space ? 1 : 0, in.views_above,
                     in.layers_above, g_views_above_names);
    }
    tree.last_block = block;
    tree.logged_once = true;
    if (diag) {
        const u64 now = now_ns();
        if (now - tree.last_status_ns >= 2000000000ull) {
            tree.last_status_ns = now;
            u64 status = 0;
            if (compositing_status(layer, status) && status != tree.last_status) {
                tree.last_status = status;
                std::fprintf(stderr,
                             "[direct-display] layer=%p ca-status=0x%llx (%s)\n",
                             layer_ref, static_cast<unsigned long long>(status),
                             status == 0 ? "direct" : "composited");
            }
        }
    }
}

void direct_display_restore(DirectDisplayTree& tree, void* layer_ref) {
    CAMetalLayer* layer = (__bridge CAMetalLayer*)layer_ref;
    CALayer* host = layer.superlayer;
    NSView* view = [host.delegate isKindOfClass:[NSView class]] ? (NSView*)host.delegate : nil;
    restore(tree, view.window, view, host);
    release_cg(tree.frame_background);
    release_cg(tree.content_background);
    release_cg(tree.host_background);
    if (tree.window_background != nullptr) {
        CFRelease(tree.window_background);
        tree.window_background = nullptr;
    }
}

}  // namespace vitreo::graphics
