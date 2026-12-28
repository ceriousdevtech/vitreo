// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_frame_pacer.mm
/// @brief MetalFramePacer on a display the test refreshes by hand, on a clock
///        of the test's own: what is shown when and with what in it, who is
///        kept waiting, and which textures it holds.

#include <gtest/gtest.h>

#include "graphics/common/present_rate.hpp"
#include "graphics/metal/metal_frame_pacer.hpp"
#include "graphics/moving_scene.hpp"

#import <Metal/Metal.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;
using namespace vitreo::graphics::moving_scene;

/// A command buffer the device lost: it never ran, and says so when told.
@interface VtrLostCommands : NSObject
@property(nonatomic, copy) MTLCommandBufferHandler handler;
@property(nonatomic, readonly) MTLCommandBufferStatus status;
@property(nonatomic, readonly) CFTimeInterval GPUEndTime;
@end

@implementation VtrLostCommands
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    self.handler = block;
}
- (MTLCommandBufferStatus)status {
    return MTLCommandBufferStatusError;
}
- (CFTimeInterval)GPUEndTime {
    return 0.0;
}
- (void)fail {
    self.handler((id<MTLCommandBuffer>)self);
    self.handler = nil;
}
@end

namespace {

using namespace std::chrono_literals;

/// Wait until @p done; false after ten seconds.
template <typename Done>
bool wait_until(Done&& done) {
    const auto from = std::chrono::steady_clock::now();
    while (!done()) {
        if (std::chrono::steady_clock::now() - from > 10s) return false;
        std::this_thread::sleep_for(200us);
    }
    return true;
}

/// A display that refreshes when the test says so.
class HandScreen final : public PictureScreen {
public:
    /// How long a picture takes on the test's clock.
    static constexpr double kMaking = 0.0015;

    void start(std::function<void(const Refresh&)> show) override {
        std::lock_guard<std::mutex> lock(m_mu);
        m_show = std::move(show);
    }
    void stop() override {
        std::lock_guard<std::mutex> lock(m_mu);
        m_show = nullptr;
    }
    double refreshes_per_second() const override { return 120.0; }
    /// Asked once for every finished frame and once for the picture before it.
    double clock(double) const override {
        const u32 before = m_asked++;
        return m_now + (before == m_asked_at_set ? 0.0 : kMaking);
    }

    void set_clock(double now) {
        m_now = now;
        m_asked_at_set = m_asked.load();
    }
    [[nodiscard]] u32 asked() const { return m_asked; }
    /// @p into: what a picture goes into; nil for a display that takes none.
    bool refresh(double at, id<MTLTexture> into) {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_show) return false;
        m_into = into;
        m_show({at, 0.0});
        return true;
    }
    Target target() override { return {(__bridge void*)m_into, nullptr}; }

private:
    std::mutex m_mu;
    std::function<void(const Refresh&)> m_show;
    id<MTLTexture> m_into = nil;
    mutable std::atomic<u32> m_asked{0};
    std::atomic<u32> m_asked_at_set{0};
    std::atomic<double> m_now{0.0};
};

struct Shown {
    bool any = false, generated = false;
    Pixels pixels;
};

class FramePacerTest : public ::testing::Test {
protected:
    static constexpr u32 kWidth = 320, kHeight = 200;
    /// The first frame with a picture before it: six frame times make a rate,
    /// and the frame before the first pair is kept from then on.
    static constexpr u32 kFirstPicture = 8;

    void SetUp() override {
        m_device = MTLCreateSystemDefaultDevice();
        if (m_device == nil) GTEST_SKIP() << "no Metal device";
        m_queue = [m_device newCommandQueue];
        auto screen = std::make_unique<HandScreen>();
        m_screen = screen.get();
        m_pacer = MetalFramePacer::create((__bridge void*)m_device, MTLPixelFormatBGRA8Unorm, std::move(screen));
        ASSERT_NE(m_pacer, nullptr);
        m_pacer->start();
    }
    void TearDown() override {
        if (m_pacer) m_pacer->stop();
        reset_present_rate_for_testing();
    }

    static Pixels frame(double n, u32 width = kWidth, u32 height = kHeight) {
        return ground(width, height, 6.0 * n, 2.0 * n);
    }

    /// Commands that write @p pixels into a texture claimed for them; not
    /// committed yet.
    id<MTLCommandBuffer> drawing(const Pixels& pixels, u32 width, u32 height, u32 sync_interval) {
        id<MTLTexture> texture = (__bridge id<MTLTexture>)m_pacer->claim(width, height, sync_interval, false);
        EXPECT_TRUE(texture != nil || m_stopping);
        if (texture == nil) return nil;
        m_textures.push_back({texture});
        id<MTLBuffer> source = [m_device newBufferWithBytes:pixels.data()
                                                     length:pixels.size() * 4
                                                    options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> commands = [m_queue commandBuffer];
        id<MTLBlitCommandEncoder> copy = [commands blitCommandEncoder];
        [copy copyFromBuffer:source
                   sourceOffset:0
              sourceBytesPerRow:width * 4
            sourceBytesPerImage:width * height * 4
                     sourceSize:MTLSizeMake(width, height, 1)
                      toTexture:texture
               destinationSlice:0
               destinationLevel:0
              destinationOrigin:MTLOriginMake(0, 0, 0)];
        [copy endEncoding];
        m_pacer->submit((__bridge void*)commands);
        return commands;
    }

    /// The program finishes a frame at @p at on the test's clock, and with
    /// @p picture the one before it is made.
    void finish(const Pixels& pixels, double at, bool picture, u32 sync_interval = 0, u32 width = kWidth,
                u32 height = kHeight) {
        m_screen->set_clock(at);
        const u32 asked = m_screen->asked();
        [drawing(pixels, width, height, sync_interval) commit];
        ASSERT_TRUE(wait_until([&] { return m_screen->asked() >= asked + (picture ? 2 : 1); }))
            << (picture ? "no picture was made" : "the frame never finished");
    }

    /// What the display shows from a refresh at @p at on.
    Shown refresh(double at, u32 width = kWidth, u32 height = kHeight) {
        MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                        width:width
                                                                                       height:height
                                                                                    mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> screen = [m_device newTextureWithDescriptor:desc];
        // No frame has a pixel without alpha: one left over is not written yet.
        Pixels pixels(usize{width} * height, 0u);
        const MTLRegion all = MTLRegionMake2D(0, 0, width, height);
        [screen replaceRegion:all mipmapLevel:0 withBytes:pixels.data() bytesPerRow:width * 4];
        reset_present_rate_for_testing();
        EXPECT_TRUE(m_screen->refresh(at, screen));
        const ShownPictures count = shown_pictures(present_clock_ns());
        Shown shown{count.all != 0, count.generated != 0, {}};
        if (!shown.any) return shown;
        EXPECT_TRUE(wait_until([&] {
            [screen getBytes:pixels.data() bytesPerRow:width * 4 fromRegion:all mipmapLevel:0];
            return std::ranges::find(pixels, 0u) == pixels.end();
        })) << "the picture never reached the display";
        shown.pixels = std::move(pixels);
        return shown;
    }

    /// 60 frames a second up to frame @p last, each shown as it comes.
    void run_in(u32 last) {
        for (u32 n = 1; n <= last; ++n) {
            finish(frame(n), at(n), n >= kFirstPicture);
            (void)refresh(at(n) + 0.003);
            (void)refresh(at(n) + 0.003 + 1.0 / 120);
        }
    }
    static double at(u32 n) { return 1.0 + n / 60.0; }

    struct Watched {
        __weak id<MTLTexture> texture;
    };
    /// Textures handed out so far that still exist.
    [[nodiscard]] usize alive() const {
        @autoreleasepool {
            std::vector<const void*> seen;
            for (const Watched& watched : m_textures) {
                id<MTLTexture> texture = watched.texture;
                const void* address = (__bridge const void*)texture;
                if (texture != nil && std::ranges::find(seen, address) == seen.end()) seen.push_back(address);
            }
            return seen.size();
        }
    }

    id<MTLDevice> m_device = nil;
    id<MTLCommandQueue> m_queue = nil;
    HandScreen* m_screen = nullptr;
    std::shared_ptr<MetalFramePacer> m_pacer;
    std::vector<Watched> m_textures;
    std::atomic<bool> m_stopping{false};  ///< frames are not taken any more
};

// 60 frames a second on a display of 120: from the eighth frame on every
// refresh has a picture, in the order generated, real. A real frame is shown
// exactly as the program drew it.
TEST_F(FramePacerTest, ShowsTheMadePictureThenTheFrame) {
    @autoreleasepool {
        for (u32 n = 1; n <= 14; ++n) {
            SCOPED_TRACE("frame " + std::to_string(n));
            const Pixels drawn = frame(n);
            const bool picture = n >= kFirstPicture;
            finish(drawn, at(n), picture);
            const Shown first = refresh(at(n) + 0.003), second = refresh(at(n) + 0.003 + 1.0 / 120);
            ASSERT_TRUE(first.any);
            EXPECT_EQ(first.generated, picture);
            EXPECT_EQ(second.any, picture) << "a frame without a picture does not wait";
            EXPECT_FALSE(second.generated);
            EXPECT_TRUE((picture ? second : first).pixels == drawn);
            if (picture) {
                EXPECT_GT(psnr(first.pixels, frame(n - 0.5)), 27.0);
                EXPECT_FALSE(first.pixels == drawn);
                EXPECT_FALSE(first.pixels == frame(n - 1));
            }
        }
    }
}

TEST_F(FramePacerTest, ACutOrAStandstillShowsRealFramesOnly) {
    @autoreleasepool {
        run_in(10);
        // The same frame again, then a different scene.
        const Pixels other = ground(kWidth, kHeight, 7000.0, 4000.0);
        const Pixels* const frames[] = {nullptr, &other};
        u32 n = 11;
        for (const Pixels* next : frames) {
            const Pixels drawn = next != nullptr ? *next : frame(10);
            finish(drawn, at(n), true);
            const Shown first = refresh(at(n) + 0.003);
            ASSERT_TRUE(first.any);
            EXPECT_FALSE(first.generated);
            EXPECT_TRUE(first.pixels == drawn) << "shown at once, not half a frame time later";
            EXPECT_FALSE(refresh(at(n) + 0.003 + 1.0 / 120).any);
            ++n;
        }
    }
}

// Every texture is one of a few, however long it runs, and all of them go.
TEST_F(FramePacerTest, HoldsAFewTexturesAndLetsAllOfThemGo) {
    @autoreleasepool {
        run_in(60);
        EXPECT_LE(m_pacer->textures(), 5u) << "frames and pictures of a program that is not behind";
        EXPECT_LE(alive(), 3u);
        EXPECT_GE(alive(), 1u);
    }
    m_pacer->stop();
    m_pacer.reset();
    EXPECT_TRUE(wait_until([&] { return alive() == 0; })) << alive() << " textures are left";
}

// The window changes its size while the GPU makes a picture of the old one.
TEST_F(FramePacerTest, ANewSizeWhileAPictureIsBeingMade) {
    @autoreleasepool {
        run_in(10);
        constexpr u32 kWide = 400, kHigh = 240;
        u32 n = 11;
        for (u32 turn = 0; turn < 6; ++turn) {
            // The frame that starts a picture, and one of another size behind
            // it, without waiting for either.
            const u32 asked = m_screen->asked();
            m_screen->set_clock(at(n));
            [drawing(frame(n), kWidth, kHeight, 0) commit];
            [drawing(frame(n + 1, kWide, kHigh), kWide, kHigh, 0) commit];
            // Both frames are finished, and the picture.
            ASSERT_TRUE(wait_until([&] { return m_screen->asked() >= asked + 3; }));
            const Shown shown = refresh(at(n) + 0.012, kWide, kHigh);
            ASSERT_TRUE(shown.any);
            EXPECT_FALSE(shown.generated);
            EXPECT_TRUE(shown.pixels == frame(n + 1, kWide, kHigh)) << "the new size, and at once";
            n += 2;
            // Back to the first size, until there are pictures again.
            for (u32 i = 1; i <= kFirstPicture + 1; ++i, ++n) {
                finish(frame(n), at(n), i >= kFirstPicture);
                (void)refresh(at(n) + 0.012);
            }
        }
        EXPECT_LE(m_pacer->textures(), 7u);
    }
    m_pacer->stop();
    m_pacer.reset();
    EXPECT_TRUE(wait_until([&] { return alive() == 0; })) << alive() << " textures are left";
}

// The device is lost while a picture is being made: the frame that never ran
// is not shown, nothing is made from it, and nothing is left behind.
TEST_F(FramePacerTest, AFrameTheDeviceLostIsNeitherShownNorUsed) {
    @autoreleasepool {
        run_in(10);
        VtrLostCommands* lost = [VtrLostCommands new];
        m_screen->set_clock(at(11));
        const u32 asked = m_screen->asked();
        [drawing(frame(11), kWidth, kHeight, 0) commit];
        ASSERT_TRUE(wait_until([&] { return m_screen->asked() > asked; }));
        @autoreleasepool {
            id<MTLTexture> texture = (__bridge id<MTLTexture>)m_pacer->claim(kWidth, kHeight, 0, false);
            ASSERT_NE(texture, nil);
            m_textures.push_back({texture});
            m_pacer->submit((__bridge void*)lost);
        }
        [lost fail];
        ASSERT_TRUE(wait_until([&] { return m_screen->asked() >= asked + 2; }));
        (void)refresh(at(11) + 0.003);
        const Shown last = refresh(at(11) + 0.012);
        ASSERT_TRUE(last.any);
        EXPECT_TRUE(last.pixels == frame(11));
        EXPECT_FALSE(refresh(at(12) + 0.012).any) << "the lost frame";
        // The device is back: the next frame starts afresh.
        finish(frame(13), at(13), false);
        const Shown next = refresh(at(13) + 0.003);
        ASSERT_TRUE(next.any);
        EXPECT_FALSE(next.generated);
        EXPECT_TRUE(next.pixels == frame(13));

        // And gone for good, with a picture on its way.
        for (u32 n = 14; n < 14 + kFirstPicture; ++n) {
            finish(frame(n), at(n), false);
            (void)refresh(at(n) + 0.012);
        }
        [drawing(frame(30), kWidth, kHeight, 0) commit];
        m_pacer->stop();
        EXPECT_FALSE(m_screen->refresh(at(31), nil));
        EXPECT_EQ(m_pacer->claim(kWidth, kHeight, 1, false), nullptr) << "and nobody waits";
    }
    m_pacer.reset();
    EXPECT_TRUE(wait_until([&] { return alive() == 0; })) << alive() << " textures are left";
}

// A synchronized program is held to the display's pace, and only a few frames
// lie between the two.
TEST_F(FramePacerTest, VsyncHoldsTheProgramBack) {
    @autoreleasepool {
        const Pixels pixels = frame(1);
        std::atomic<u32> frames{0};
        std::thread program([&] {
            while (!m_stopping) {
                @autoreleasepool {
                    [drawing(pixels, kWidth, kHeight, 1) commit];
                    ++frames;
                }
            }
        });
        const auto from = std::chrono::steady_clock::now();
        u32 refreshes = 0;
        for (; refreshes < 100; ++refreshes) {
            m_screen->set_clock(1.0 + refreshes / 120.0);
            (void)m_screen->refresh(1.0 + refreshes / 120.0, nil);
            std::this_thread::sleep_for(2ms);
            // Should this thread not get to run for a while, the pacer takes
            // the display for asleep and goes on at its pace.
            const std::chrono::duration<double> took = std::chrono::steady_clock::now() - from;
            EXPECT_LE(frames, refreshes + 6 + took.count() * 120.0);
            if (HasFailure()) break;
        }
        EXPECT_GT(frames, 30u) << "and it does go on";
        m_stopping = true;
        m_pacer->stop();  // whoever waits is let go
        program.join();
    }
}

// Without synchronization nothing waits for the display, not even for one
// that shows nothing at all.
TEST_F(FramePacerTest, WithoutVsyncTheDisplayHoldsNobody) {
    @autoreleasepool {
        run_in(10);
        const Pixels pixels = frame(1);
        const DisplayWaits before = display_waits();
        for (u32 n = 11; n < 111; ++n) {
            m_screen->set_clock(at(n));
            const u32 asked = m_screen->asked();
            [drawing(pixels, kWidth, kHeight, 0) commit];
            ASSERT_TRUE(wait_until([&] { return m_screen->asked() > asked; }));
        }
        const DisplayWaits after = display_waits();
        EXPECT_LT(static_cast<double>(after.ns - before.ns) / 1e9, 0.1) << "in 100 frames";
        EXPECT_LE(m_pacer->textures(), 7u);
    }
}

TEST_F(FramePacerTest, FormatsOfHighDynamicRangeAreNotHandled) {
    EXPECT_TRUE(MetalFramePacer::handles(MTLPixelFormatBGRA8Unorm_sRGB));
    EXPECT_TRUE(MetalFramePacer::handles(MTLPixelFormatRGB10A2Unorm));
    EXPECT_FALSE(MetalFramePacer::handles(MTLPixelFormatRGBA16Float));
    EXPECT_EQ(MetalFramePacer::create((__bridge void*)m_device, MTLPixelFormatRGBA16Float, std::make_unique<HandScreen>()),
              nullptr);
}

}  // namespace
