// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_frame_generation_presents.mm
/// @brief Swap chains while the user turns frame generation on and off: who
///        shows their frames, that every present goes through, and which
///        content is left alone.

#include <gtest/gtest.h>

#include "graphics/common/frame_generation.hpp"
#include "graphics/contracts/backend_swap_chain.hpp"
#include "graphics/metal/metal_device.hpp"

#import <AppKit/NSView.h>
#import <QuartzCore/CAMetalLayer.h>

#include <array>
#include <chrono>
#include <functional>
#include <memory>

using namespace vitreo;
using namespace vitreo::graphics;
using namespace std::chrono_literals;

namespace {

class FrameGenerationPresents : public ::testing::Test {
protected:
    void SetUp() override {
        if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
        m_view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 640, 360)];
        m_view.wantsLayer = YES;
        m_view.layer = [CALayer layer];
        m_desc.native_view = (__bridge void*)m_view;
        m_desc.width = 640;
        m_desc.height = 360;
        m_desc.pixel_format = PixelFormat::BGRA8Unorm;
        m_desc.buffer_count = 2;
    }
    void TearDown() override { set_frame_generation(false); }

    [[nodiscard]] CAMetalLayer* layer() const {
        for (CALayer* sub in m_view.layer.sublayers) {
            if ([sub isKindOfClass:[CAMetalLayer class]]) return (CAMetalLayer*)sub;
        }
        return nil;
    }
    /// The pacer has the layer: after a present with synchronization the layer
    /// does not wait for the display itself.
    [[nodiscard]] bool paced() const {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, false);
        return !layer().displaySyncEnabled;
    }
    void present(BackendSwapChain& chain, unsigned sync_interval = 1) {
        const float shade = static_cast<float>(m_presents++ % 16) / 16.0f;
        ASSERT_TRUE(chain.clear_back_buffer({shade, 0.5f, 1.0f - shade, 1.0f}));
        ASSERT_TRUE(chain.present(sync_interval, 0));
        const auto done = MetalDevice::instance().flush_completion();
        ASSERT_TRUE(done && done->wait()) << "present " << m_presents;
    }
    /// Present until @p done; false after @p limit.
    bool present_until(BackendSwapChain& chain, const std::function<bool()>& done, std::chrono::duration<double> limit) {
        const auto from = std::chrono::steady_clock::now();
        while (!done()) {
            present(chain);
            if (HasFatalFailure() || std::chrono::steady_clock::now() - from > limit) return false;
        }
        return true;
    }

    NSView* m_view = nil;
    BackendSwapChainDesc m_desc{};
    u32 m_presents = 0;
};

TEST_F(FrameGenerationPresents, TheSwitchTakesEffectWhileTheProgramRuns) {
    @autoreleasepool {
        const auto chain = MetalDevice::instance().create_swap_chain(m_desc);
        ASSERT_TRUE(chain && chain->valid());
        for (int i = 0; i < 5; ++i) present(*chain);
        EXPECT_FALSE(paced()) << "off by default";
        for (int turn = 0; turn < 3; ++turn) {
            SCOPED_TRACE(turn);
            set_frame_generation(true);
            ASSERT_TRUE(present_until(*chain, [&] { return paced(); }, 20s));
            NSArray<CALayer*>* layers = m_view.layer.sublayers;
            EXPECT_TRUE(layers.count == 2 && layers[1] == layer() && layers[0].animationKeys.count == 1)
                << "macOS has something to compose at every refresh";
            for (const unsigned interval : {0u, 1u, 0u, 2u, 1u, 0u, 1u}) present(*chain, interval);
            set_frame_generation(false);
            ASSERT_TRUE(present_until(*chain, [&] { return !paced(); }, 5s));
            EXPECT_EQ(m_view.layer.sublayers.count, 1u);
            for (int i = 0; i < 5; ++i) present(*chain);
        }
        // The chain goes while its frames are being shown.
        set_frame_generation(true);
        ASSERT_TRUE(present_until(*chain, [&] { return paced(); }, 20s));
        ASSERT_TRUE(chain->clear_back_buffer({0, 0, 0, 1}));
        ASSERT_TRUE(chain->present(1, 0));
    }
    const auto done = MetalDevice::instance().flush_completion();
    EXPECT_TRUE(done && done->wait());
    EXPECT_EQ(m_view.layer.sublayers.count, 0u);
}

// A window that is dragged larger makes one swap chain after the other.
TEST_F(FrameGenerationPresents, AWindowThatChangesItsSize) {
    @autoreleasepool {
        set_frame_generation(true);
        const auto chain = MetalDevice::instance().create_swap_chain(m_desc);
        ASSERT_TRUE(chain && chain->valid());
        ASSERT_TRUE(present_until(*chain, [&] { return paced(); }, 20s));
        for (unsigned width = 660; width <= 800; width += 20) {
            ASSERT_TRUE(chain->resize(width, 360, PixelFormat::BGRA8Unorm, 2));
            present(*chain, 0);
            present(*chain);
        }
        EXPECT_TRUE(present_until(*chain, [&] { return paced(); }, 5s)) << "and on it goes at the last size";
    }
}

// Layers over other layers, high dynamic range and pictures placed inside the
// window are shown as ever.
TEST_F(FrameGenerationPresents, OtherContentIsLeftAlone) {
    @autoreleasepool {
        set_frame_generation(true);
        auto& device = MetalDevice::instance();
        {
            // The programs are compiled from here on: "not yet" is no longer
            // a reason for a chain to stay as it is.
            const auto chain = device.create_swap_chain(m_desc);
            ASSERT_TRUE(chain && chain->valid());
            ASSERT_TRUE(present_until(*chain, [&] { return paced(); }, 20s));
            ASSERT_TRUE(chain->set_color_space(BackendColorSpace::Bt2020SrgbGamma));
            EXPECT_TRUE(present_until(*chain, [&] { return !paced(); }, 5s)) << "other colours";
            ASSERT_TRUE(chain->set_color_space(BackendColorSpace::Srgb));
            EXPECT_TRUE(present_until(*chain, [&] { return paced(); }, 5s)) << "and back";
        }
        BackendSwapChainDesc transparent = m_desc, high_range = m_desc, tiny = m_desc;
        transparent.premultiplied_alpha = true;
        high_range.pixel_format = PixelFormat::RGBA16Float;
        for (const BackendSwapChainDesc& desc : {transparent, high_range}) {
            const auto chain = device.create_swap_chain(desc);
            ASSERT_TRUE(chain && chain->valid());
            present(*chain);
            EXPECT_FALSE(present_until(*chain, [&] { return paced(); }, 0.3s));
        }
        // Too small to look for motion in: shown by the pacer, frame by frame.
        tiny.width = 64;
        tiny.height = 48;
        const auto chain = device.create_swap_chain(tiny);
        ASSERT_TRUE(chain && chain->valid());
        for (int i = 0; i < 20; ++i) present(*chain, i % 2);
    }
}

}  // namespace
