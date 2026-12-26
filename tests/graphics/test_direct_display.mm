// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_direct_display.mm
/// @brief Direct-to-display eligibility (graphics/common/direct_display.hpp)
///        and the AppKit tree it cleans (graphics/metal/metal_direct_display.hpp).

#include <gtest/gtest.h>

#include "graphics/common/direct_display.hpp"
#include "graphics/metal/metal_direct_display.hpp"

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include <cstdlib>

using namespace vitreo::graphics;

namespace {

DirectDisplayInputs eligible_inputs() {
    DirectDisplayInputs in{};
    in.enabled = true;
    in.layer_opaque = true;
    in.window_opaque = true;
    in.layer_frame = {0, 0, 2560, 1440};
    in.host_bounds = {0, 0, 2560, 1440};
    in.host_in_window = {0, 0, 2560, 1440};
    in.window_width = 2560;
    in.window_height = 1440;
    in.window_frame = {0, 0, 2560, 1440};
    in.screen_frame = {0, 0, 2560, 1440};
    return in;
}

}  // namespace

TEST(DirectDisplayModel, FullScreenOpaqueLayerIsEligible) {
    EXPECT_EQ(direct_display_block(eligible_inputs()), DirectDisplayBlock::None);
}

TEST(DirectDisplayModel, SecondMonitorFrameIsEligible) {
    auto in = eligible_inputs();
    in.window_frame = {2560, 0, 2560, 1440};
    in.screen_frame = {2560, 0, 2560, 1440};
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::None);
}

TEST(DirectDisplayModel, EachConditionBlocks) {
    auto in = eligible_inputs();
    in.enabled = false;
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::Disabled);

    in = eligible_inputs();
    in.composition_mode = true;
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::Composition);

    in = eligible_inputs();
    in.placement_active = true;
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::Placement);

    in = eligible_inputs();
    in.layer_opaque = false;  // DXGI_ALPHA_MODE_PREMULTIPLIED
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::Translucent);

    in = eligible_inputs();
    in.window_opaque = false;  // WS_EX_LAYERED, region-shaped
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::Translucent);

    in = eligible_inputs();
    in.layer_frame = {320, 0, 1920, 1440};  // 4:3 mode pillarboxed
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::Letterboxed);

    in = eligible_inputs();
    in.host_in_window = {0, 0, 2560, 1412};  // under a title bar
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::ViewNotCovering);

    in = eligible_inputs();
    in.window_frame = {100, 100, 1280, 720};
    in.window_width = 1280;
    in.window_height = 720;
    in.layer_frame = in.host_bounds = in.host_in_window = {0, 0, 1280, 720};
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::NotFullScreen);

    in = eligible_inputs();
    in.views_above = 1;  // a child control over the game
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::ViewsAbove);

    in = eligible_inputs();
    in.layers_above = 1;
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::LayersAbove);
}

TEST(DirectDisplayModel, SpaceCountsAsFullScreenWhileFrameAnimates) {
    auto in = eligible_inputs();
    in.window_frame = {0, 0, 2000, 1100};
    in.window_in_fullscreen_space = true;
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::None);
}

TEST(DirectDisplayModel, CoverToleratesHalfPoint) {
    EXPECT_TRUE(direct_display_rect_covers({-0.25, 0.25, 100.2, 99.8}, {0, 0, 100, 100}));
    EXPECT_FALSE(direct_display_rect_covers({1, 0, 99, 100}, {0, 0, 100, 100}));
    EXPECT_FALSE(direct_display_rect_covers({0, 0, 100, 100}, {0, 0, 0, 0}));
}

namespace {

struct Tree {
    NSWindow* window = nil;
    NSView* content = nil;
    NSView* host = nil;
    CAMetalLayer* layer = nil;
};

Tree make_tree(NSRect frame) {
    [NSApplication sharedApplication];
    Tree t;
    t.window = [[NSWindow alloc] initWithContentRect:frame
                                           styleMask:NSWindowStyleMaskBorderless
                                             backing:NSBackingStoreBuffered
                                               defer:NO];
    t.window.releasedWhenClosed = NO;
    t.window.opaque = YES;
    t.window.backgroundColor = [NSColor blackColor];
    const NSRect bounds = NSMakeRect(0, 0, frame.size.width, frame.size.height);
    t.content = [[NSView alloc] initWithFrame:bounds];
    t.content.wantsLayer = YES;
    t.content.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    t.window.contentView = t.content;
    t.host = [[NSView alloc] initWithFrame:bounds];
    t.host.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    t.host.wantsLayer = YES;
    t.host.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    [t.content addSubview:t.host];
    t.layer = [CAMetalLayer layer];
    t.layer.device = MTLCreateSystemDefaultDevice();
    t.layer.opaque = YES;
    t.layer.frame = NSRectToCGRect(bounds);
    [t.host.layer addSublayer:t.layer];
    return t;
}

bool clear(CGColorRef c) { return c == nullptr || CGColorGetAlpha(c) == 0.0; }

}  // namespace

TEST(DirectDisplayTreeTest, ClearsPlatesWhileFullScreenAndRestoresAfter) {
    if (MTLCreateSystemDefaultDevice() == nil) GTEST_SKIP() << "no Metal device";
    NSScreen* screen = [NSScreen mainScreen];
    if (screen == nil) GTEST_SKIP() << "no screen";
    ::unsetenv("VITREO_DIRECT_DISPLAY");
    @autoreleasepool {
        Tree t = make_tree(screen.frame);
        if (t.window.screen == nil) GTEST_SKIP() << "offscreen window has no screen";
        void* layer = (__bridge void*)t.layer;
        EXPECT_EQ(direct_display_block(direct_display_inputs(layer, false, false)),
                  DirectDisplayBlock::None);

        DirectDisplayTree tree;
        direct_display_update(tree, layer, false, false);
        EXPECT_TRUE(tree.applied);
        EXPECT_EQ(t.window.backgroundColor.alphaComponent, 0.0);
        EXPECT_TRUE(t.window.opaque);  // hit-testing stays on the rectangle
        EXPECT_TRUE(clear(t.content.layer.backgroundColor));
        EXPECT_TRUE(clear(t.host.layer.backgroundColor));

        // A plate painted back by a style change is cleared again.
        t.content.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        direct_display_update(tree, layer, false, false);
        EXPECT_TRUE(clear(t.content.layer.backgroundColor));

        // Leaving full screen: the window shrinks and the plates come back.
        [t.window setFrame:NSMakeRect(screen.frame.origin.x + 100,
                                      screen.frame.origin.y + 100, 640, 480)
                   display:NO];
        t.layer.frame = CGRectMake(0, 0, 640, 480);
        direct_display_update(tree, layer, false, false);
        EXPECT_FALSE(tree.applied);
        EXPECT_EQ(tree.last_block, DirectDisplayBlock::NotFullScreen);
        EXPECT_GT(t.window.backgroundColor.alphaComponent, 0.0);
        EXPECT_FALSE(clear(t.content.layer.backgroundColor));
        EXPECT_FALSE(clear(t.host.layer.backgroundColor));
        direct_display_restore(tree, layer);
        [t.window close];
    }
}

TEST(DirectDisplayTreeTest, ViewAboveOrLetterboxKeepsPlates) {
    if (MTLCreateSystemDefaultDevice() == nil) GTEST_SKIP() << "no Metal device";
    NSScreen* screen = [NSScreen mainScreen];
    if (screen == nil) GTEST_SKIP() << "no screen";
    @autoreleasepool {
        Tree t = make_tree(screen.frame);
        if (t.window.screen == nil) GTEST_SKIP() << "offscreen window has no screen";
        void* layer = (__bridge void*)t.layer;

        // An empty view above (input/tracking/layer-hosting plate with no
        // contents) draws nothing and does not count.
        NSView* empty = [[NSView alloc] initWithFrame:t.content.bounds];
        empty.wantsLayer = YES;
        [t.content addSubview:empty];
        DirectDisplayTree tree;
        EXPECT_EQ(direct_display_inputs(layer, false, false).views_above, 0u);
        direct_display_update(tree, layer, false, false);
        EXPECT_EQ(tree.last_block, DirectDisplayBlock::None);
        EXPECT_TRUE(tree.applied);

        // A view above that paints (a background colour, or layer contents)
        // blocks, and the plates come back.
        NSView* overlay = [[NSView alloc] initWithFrame:NSMakeRect(10, 10, 50, 50)];
        overlay.wantsLayer = YES;
        overlay.layer.backgroundColor = CGColorGetConstantColor(kCGColorWhite);
        [t.content addSubview:overlay];
        direct_display_update(tree, layer, false, false);
        EXPECT_EQ(tree.last_block, DirectDisplayBlock::ViewsAbove);
        EXPECT_FALSE(tree.applied);
        EXPECT_FALSE(clear(t.host.layer.backgroundColor));
        overlay.hidden = YES;
        direct_display_update(tree, layer, false, false);
        EXPECT_TRUE(tree.applied);
        overlay.hidden = NO;
        overlay.layer.backgroundColor = nil;
        CALayer* image = [CALayer layer];
        image.frame = CGRectMake(0, 0, 10, 10);
        image.contents = (__bridge id)CGColorGetConstantColor(kCGColorBlack);
        [overlay.layer addSublayer:image];
        EXPECT_EQ(direct_display_inputs(layer, false, false).views_above, 1u);
        image.contents = nil;
        EXPECT_EQ(direct_display_inputs(layer, false, false).views_above, 0u);
        [overlay removeFromSuperview];
        [empty removeFromSuperview];
        // A painting sibling *layer* above the Metal layer blocks; an empty
        // one does not.
        CALayer* sibling = [CALayer layer];
        sibling.frame = t.layer.frame;
        [t.host.layer addSublayer:sibling];
        EXPECT_EQ(direct_display_inputs(layer, false, false).layers_above, 0u);
        sibling.backgroundColor = CGColorGetConstantColor(kCGColorWhite);
        EXPECT_EQ(direct_display_inputs(layer, false, false).layers_above, 1u);
        [sibling removeFromSuperlayer];
        direct_display_update(tree, layer, false, false);
        EXPECT_TRUE(tree.applied);

        // Pillarboxed: the black plate is the bars, it must stay.
        const CGRect full = t.layer.frame;
        t.layer.frame = CGRectMake(full.size.width / 8, 0, full.size.width * 3 / 4,
                                   full.size.height);
        direct_display_update(tree, layer, false, false);
        EXPECT_EQ(tree.last_block, DirectDisplayBlock::Letterboxed);
        EXPECT_FALSE(clear(t.host.layer.backgroundColor));
        EXPECT_GT(t.window.backgroundColor.alphaComponent, 0.0);
        direct_display_restore(tree, layer);
        [t.window close];
    }
}

TEST(DirectDisplayTreeTest, SwitchOffKeepsTree) {
    if (MTLCreateSystemDefaultDevice() == nil) GTEST_SKIP() << "no Metal device";
    DirectDisplayInputs in = eligible_inputs();
    in.enabled = false;
    EXPECT_EQ(direct_display_block(in), DirectDisplayBlock::Disabled);
}
