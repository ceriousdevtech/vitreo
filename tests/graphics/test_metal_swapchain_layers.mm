// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_metal_swapchain_layers.mm
/// @brief Several composition swapchains on one view each keep a CAMetalLayer.
///        A window flip-model swapchain still replaces every leftover layer.

#include <gtest/gtest.h>

#include "graphics/common/present_rate.hpp"
#include "graphics/contracts/backend_swap_chain.hpp"
#include "graphics/metal/metal_device.hpp"

#import <AppKit/NSView.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/runtime.h>

#include <chrono>
#include <memory>
#include <thread>
#include <vector>

using namespace vitreo::graphics;

namespace {

NSView* make_host_view() {
    NSView* view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 320, 240)];
    [view setWantsLayer:YES];
    [view setLayer:[CALayer layer]];
    return view;
}

std::vector<CALayer*> metal_sublayers(NSView* view) {
    std::vector<CALayer*> layers;
    for (CALayer* sub in view.layer.sublayers) {
        if ([sub isKindOfClass:[CAMetalLayer class]]) layers.push_back(sub);
    }
    return layers;
}

BackendSwapChainDesc swap_desc(NSView* view, bool preserve_siblings) {
    BackendSwapChainDesc desc{};
    desc.native_view = reinterpret_cast<void*>(view);
    desc.width = 64;
    desc.height = 48;
    desc.pixel_format = PixelFormat::BGRA8Unorm;
    desc.buffer_count = 2;
    desc.vsync = false;
    desc.preserve_sibling_metal_layers = preserve_siblings;
    return desc;
}

}  // namespace

TEST(MetalSwapchainLayers, CompositionLayersKeepSiblingMetalLayers) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";

    @autoreleasepool {
        NSView* view = make_host_view();
        auto first = device.create_swap_chain(swap_desc(view, true));
        auto second = device.create_swap_chain(swap_desc(view, true));
        ASSERT_NE(first, nullptr);
        ASSERT_TRUE(first->valid());
        ASSERT_NE(second, nullptr);
        ASSERT_TRUE(second->valid());

        const std::vector<CALayer*> both = metal_sublayers(view);
        ASSERT_EQ(both.size(), 2u);
        EXPECT_NE(both[0], both[1]);

        first.reset();
        const std::vector<CALayer*> remaining = metal_sublayers(view);
        ASSERT_EQ(remaining.size(), 1u);
        EXPECT_EQ(remaining[0], both[1]);

        second.reset();
        EXPECT_TRUE(metal_sublayers(view).empty());
        [view release];
    }
}

TEST(MetalSwapchainLayers, OrdinarySwapchainReplacesPreviousOrdinaryLayer) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";

    @autoreleasepool {
        NSView* view = make_host_view();
        auto first = device.create_swap_chain(swap_desc(view, false));
        ASSERT_NE(first, nullptr);
        ASSERT_TRUE(first->valid());
        const std::vector<CALayer*> before = metal_sublayers(view);
        ASSERT_EQ(before.size(), 1u);

        auto second = device.create_swap_chain(swap_desc(view, false));
        ASSERT_NE(second, nullptr);
        ASSERT_TRUE(second->valid());
        const std::vector<CALayer*> after = metal_sublayers(view);
        ASSERT_EQ(after.size(), 1u);
        EXPECT_NE(after[0], before[0]);

        // A later window swapchain still clears composition layers too.
        auto composition = device.create_swap_chain(swap_desc(view, true));
        ASSERT_NE(composition, nullptr);
        ASSERT_EQ(metal_sublayers(view).size(), 2u);
        auto window = device.create_swap_chain(swap_desc(view, false));
        ASSERT_NE(window, nullptr);
        ASSERT_TRUE(window->valid());
        EXPECT_EQ(metal_sublayers(view).size(), 1u);

        first.reset();
        second.reset();
        composition.reset();
        window.reset();
        [view release];
    }
}

namespace {

/// While it lives, CAMetalLayer gives no drawable, as when the display
/// returns none: nextDrawable blocks for a second, then gives up (Apple,
/// CAMetalLayer.allowsNextDrawableTimeout).
class NoDrawables {
public:
    NoDrawables()
        : m_method(class_getInstanceMethod([CAMetalLayer class],
                                           @selector(nextDrawable))),
          m_original(method_setImplementation(
              m_method, reinterpret_cast<IMP>(&NoDrawables::give_up))) {}
    ~NoDrawables() { method_setImplementation(m_method, m_original); }
    NoDrawables(const NoDrawables&) = delete;
    NoDrawables& operator=(const NoDrawables&) = delete;

private:
    static id give_up(id, SEL) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        return nil;
    }
    Method m_method;
    IMP m_original;
};

/// Presents @p frames frames to a display that returns no drawable; the time
/// until the GPU has run the work submitted with the last one.
std::chrono::duration<double> present_without_drawables(unsigned interval,
                                                        int frames) {
    auto& device = MetalDevice::instance();
    NSView* view = make_host_view();
    BackendSwapChainDesc desc = swap_desc(view, false);
    desc.vsync = interval != 0;
    const NoDrawables no_drawables;
    auto chain = device.create_swap_chain(desc);
    EXPECT_TRUE(chain && chain->valid());
    if (!chain || !chain->valid()) return {};
    const auto from = std::chrono::steady_clock::now();
    for (int i = 0; i < frames; ++i) {
        EXPECT_TRUE(chain->clear_back_buffer({0.25f, 0.5f, 0.75f, 1.0f}));
        EXPECT_TRUE(chain->present(interval, 0));
        const auto done = device.flush_completion();
        EXPECT_TRUE(done && done->wait()) << "frame " << i;
    }
    const std::chrono::duration<double> took =
        std::chrono::steady_clock::now() - from;
    chain.reset();  // returns once its last nextDrawable has
    [view release];
    return took;
}

}  // namespace

// VK_PRESENT_MODE_IMMEDIATE_KHR and SyncInterval 0 do not wait for the
// display: the work of the next frames runs whether it takes a frame or not.
TEST(MetalSwapchainLayers, ImmediatePresentsDoNotWaitForADrawable) {
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    @autoreleasepool {
        const DisplayWaits before = display_waits();
        const auto took = present_without_drawables(0, 8);
        const DisplayWaits after = display_waits();
        // nextDrawable itself gives up after a second.
        EXPECT_LT(took.count(), 0.5);
        EXPECT_EQ(after.count, before.count);
        EXPECT_EQ(after.replaced - before.replaced, 7u)
            << "each frame replaces the one still waiting";
    }
}

// A synchronized present does wait, but not for ever: once CoreAnimation gives
// up, the waiting frames are dropped and the device goes on.
TEST(MetalSwapchainLayers, SynchronizedPresentsOutliveADisplayWithoutDrawables) {
    if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    @autoreleasepool {
        const DisplayWaits before = display_waits();
        const auto took = present_without_drawables(1, 4);
        const DisplayWaits after = display_waits();
        EXPECT_LT(took.count(), 10.0);
        EXPECT_GE(after.count - before.count, 1u);
        EXPECT_EQ(after.replaced, before.replaced);
    }
}
