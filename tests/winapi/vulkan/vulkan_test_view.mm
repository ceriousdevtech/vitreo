// SPDX-License-Identifier: LGPL-2.1-only
/// @file vulkan_test_view.mm
/// @brief A layer-backed NSView for VulkanManager tests that create a real
///        swapchain (the presentation-view service hands it to the backend).

#include "vulkan_test_view.hpp"

#import <AppKit/NSView.h>
#import <QuartzCore/CALayer.h>

namespace vitreo::test {

std::shared_ptr<void> make_vulkan_test_view(unsigned width, unsigned height) {
    NSView* view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
    [view setWantsLayer:YES];
    [view setLayer:[CALayer layer]];
    return std::shared_ptr<void>((__bridge_retained void*)view, [](void* p) { CFRelease(p); });
}

}  // namespace vitreo::test
