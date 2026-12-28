// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_frame_interpolator.mm
/// @brief MetalFrameInterpolator on scenes drawn here, for which the picture
///        half way between two frames is known: how close it comes, and what
///        it finds out about a pair.

#include <gtest/gtest.h>

#include "graphics/metal/metal_frame_interpolator.hpp"
#include "graphics/moving_scene.hpp"

#import <Metal/Metal.h>

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;
using namespace vitreo::graphics::moving_scene;

namespace {

class FrameInterpolatorTest : public ::testing::Test {
protected:
    static constexpr u32 kWidth = 640, kHeight = 360;

    void SetUp() override {
        m_device = MTLCreateSystemDefaultDevice();
        if (m_device == nil) GTEST_SKIP() << "no Metal device";
        m_queue = [m_device newCommandQueue];
        m_interpolator = MetalFrameInterpolator::create((__bridge void*)m_device, MTLPixelFormatBGRA8Unorm);
        ASSERT_NE(m_interpolator, nullptr);
        ASSERT_TRUE(m_interpolator->resize(kWidth, kHeight));
        m_out = texture(MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
    }

    id<MTLTexture> texture(MTLTextureUsage usage) {
        MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                        width:kWidth
                                                                                       height:kHeight
                                                                                    mipmapped:NO];
        desc.usage = usage;
        desc.storageMode = MTLStorageModeShared;
        return [m_device newTextureWithDescriptor:desc];
    }
    id<MTLTexture> upload(const Pixels& pixels) {
        id<MTLTexture> made = texture(MTLTextureUsageShaderRead);
        [made replaceRegion:MTLRegionMake2D(0, 0, kWidth, kHeight)
                mipmapLevel:0
                  withBytes:pixels.data()
                bytesPerRow:kWidth * 4];
        return made;
    }

    /// The picture between two frames; @p follows: the first one was the
    /// second of the pair before.
    Pixels between(const Pixels& earlier, const Pixels& later, bool follows = false) {
        id<MTLCommandBuffer> commands = [m_queue commandBuffer];
        id<MTLTexture> const from = upload(earlier);
        id<MTLTexture> const to = upload(later);
        m_interpolator->encode((__bridge void*)commands, (__bridge void*)from, (__bridge void*)to,
                               (__bridge void*)m_out, follows, m_slot);
        [commands commit];
        [commands waitUntilCompleted];
        EXPECT_EQ(commands.status, MTLCommandBufferStatusCompleted);
        m_found = m_interpolator->findings(m_slot);
        m_slot = (m_slot + 1) % MetalFrameInterpolator::kSlots;
        Pixels pixels(kWidth * kHeight);
        [m_out getBytes:pixels.data()
             bytesPerRow:kWidth * 4
              fromRegion:MTLRegionMake2D(0, 0, kWidth, kHeight)
             mipmapLevel:0];
        return pixels;
    }

    /// How close the picture half way from frame 3 to frame 4 of @p scene is
    /// to the real one, in dB, and what mixing the two frames would give.
    struct Closeness {
        double picture, mixed;
    };
    Closeness closeness(const Scene& scene) {
        const Pixels earlier = scene(kWidth, kHeight, 3.0), later = scene(kWidth, kHeight, 4.0);
        const Pixels truth = scene(kWidth, kHeight, 3.5);
        // As in a program's stream of frames: the pair before comes first.
        (void)between(scene(kWidth, kHeight, 2.0), earlier);
        const Pixels made = between(earlier, later, true);
        return {psnr(made, truth), psnr(mix(earlier, later), truth)};
    }

    id<MTLDevice> m_device = nil;
    id<MTLCommandQueue> m_queue = nil;
    id<MTLTexture> m_out = nil;
    std::unique_ptr<MetalFrameInterpolator> m_interpolator;
    MetalFrameInterpolator::Findings m_found;
    u32 m_slot = 0;
};

// A camera that turns: everything moves by the same distance.
TEST_F(FrameInterpolatorTest, FollowsAPictureThatMovesAsAWhole) {
    // Pixels a frame, and how close it comes at least.
    for (const auto [step, least] : {std::pair{4.0, 48.0}, {14.0, 37.0}, {38.0, 29.0}}) {
        const double by = step;
        const Closeness close = closeness([by](u32 w, u32 h, double t) { return ground(w, h, by * t, 0.25 * by * t); });
        RecordProperty("dB at " + std::to_string(static_cast<int>(step)), std::to_string(close.picture));
        EXPECT_TRUE(m_found.made);
        EXPECT_FALSE(m_found.cut());
        EXPECT_GT(close.picture, least) << step << " pixels a frame";
        EXPECT_GT(close.picture, close.mixed + 10.0) << step << " pixels a frame";
    }
}

// Something passes in front of a scene that moves the other way: parts of the
// scene are in one of the two frames only.
TEST_F(FrameInterpolatorTest, FollowsAnObjectAcrossAMovingScene) {
    const Closeness close = closeness([](u32 w, u32 h, double t) {
        Pixels pixels = ground(w, h, -5.0 * t, 0.0);
        put(pixels, w, ground(120, 160, 900.0, 700.0), 120, static_cast<int>(150 + 12 * t), 90);
        return pixels;
    });
    RecordProperty("dB", std::to_string(close.picture));
    EXPECT_TRUE(m_found.made);
    EXPECT_GT(close.picture, 39.0);
    EXPECT_GT(close.picture, close.mixed + 10.0);
}

// A program's own signs stay where they are while the scene behind them moves,
// and are not torn along with it.
TEST_F(FrameInterpolatorTest, LeavesWhatStandsStillInPlace) {
    constexpr u32 kSignWidth = 96, kSignHeight = 40, kLeft = 32, kTop = 280;
    const Pixels sign = letters(kSignWidth, kSignHeight);
    const Scene scene = [&](u32 w, u32 h, double t) {
        Pixels pixels = ground(w, h, 9.0 * t, 0.0);
        put(pixels, w, sign, kSignWidth, kLeft, kTop);
        return pixels;
    };
    (void)between(scene(kWidth, kHeight, 2.0), scene(kWidth, kHeight, 3.0));
    const Pixels made = between(scene(kWidth, kHeight, 3.0), scene(kWidth, kHeight, 4.0), true);
    ASSERT_TRUE(m_found.made);
    Pixels there(sign.size());
    for (u32 y = 0; y < kSignHeight; ++y) {
        for (u32 x = 0; x < kSignWidth; ++x) there[y * kSignWidth + x] = made[(kTop + y) * kWidth + kLeft + x];
    }
    RecordProperty("dB", std::to_string(psnr(there, sign)));
    EXPECT_GT(psnr(there, sign), 50.0);
}

TEST_F(FrameInterpolatorTest, KnowsTwoFramesThatDoNotDiffer) {
    const Pixels frame = ground(kWidth, kHeight, 7.0, 3.0);
    const Pixels made = between(frame, frame);
    EXPECT_TRUE(m_found.identical());
    EXPECT_FALSE(m_found.cut());
    if (m_found.made) EXPECT_GT(psnr(made, frame), 45.0);
    // One small thing that moves is a difference.
    Pixels changed = frame;
    put(changed, kWidth, Pixels(64, 0xFFFFFFFFu), 8, 300, 200);
    (void)between(frame, changed, true);
    EXPECT_FALSE(m_found.identical());
}

TEST_F(FrameInterpolatorTest, KnowsASceneCut) {
    (void)between(ground(kWidth, kHeight, 0.0, 0.0), ground(kWidth, kHeight, 6.0, 0.0));
    EXPECT_FALSE(m_found.cut());
    (void)between(ground(kWidth, kHeight, 6.0, 0.0), ground(kWidth, kHeight, 5000.0, 9000.0), true);
    EXPECT_TRUE(m_found.cut());
    EXPECT_FALSE(m_found.made);
}

// The luminance kept from the pair before gives the same picture as reading
// the frame again.
TEST_F(FrameInterpolatorTest, AStreamGivesTheSamePicturesAsSinglePairs) {
    const auto frame = [&](double t) { return ground(kWidth, kHeight, 11.0 * t, -4.0 * t); };
    (void)between(frame(0), frame(1));
    const Pixels in_stream = between(frame(1), frame(2), true);
    (void)between(frame(7), frame(9));
    EXPECT_EQ(between(frame(1), frame(2)), in_stream);
}

TEST_F(FrameInterpolatorTest, HandlesOtherSizesOneAfterTheOther) {
    EXPECT_FALSE(MetalFrameInterpolator::handles(319, 400));
    EXPECT_FALSE(m_interpolator->resize(100, 100));
    EXPECT_TRUE(m_interpolator->is_for(kWidth, kHeight)) << "what it was ready for stays";
    // Sizes that are no multiple of a cell.
    EXPECT_TRUE(m_interpolator->resize(333, 217));
    EXPECT_FALSE(m_interpolator->is_for(kWidth, kHeight));
    EXPECT_TRUE(m_interpolator->resize(kWidth, kHeight));
    const Closeness close = closeness([](u32 w, u32 h, double t) { return ground(w, h, 6.0 * t, 0.0); });
    EXPECT_GT(close.picture, 45.0);
}

}  // namespace
