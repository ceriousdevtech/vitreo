// SPDX-License-Identifier: LGPL-2.1-only
/// @file metal_frame_pacer.mm
/// @brief The textures, queues and threads of MetalFramePacer.

#import <AppKit/NSScreen.h>
#import <AppKit/NSView.h>
#import <Metal/Metal.h>
#import <QuartzCore/CADisplayLink.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CABase.h>
#import <CoreFoundation/CoreFoundation.h>
#import <dispatch/dispatch.h>
#import <pthread.h>

#include "graphics/metal/metal_frame_pacer.hpp"

#include "graphics/common/frame_generation.hpp"
#include "graphics/common/present_rate.hpp"
#include "graphics/metal/metal_frame_interpolator.hpp"
#include "graphics/metal/metal_gpu_watch.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace vitreo::graphics {

namespace {

using Picture = FramePacing::Picture;

/// Three frames under way on the GPU, as many as a program may queue by
/// default, one that waits for its refresh and one that is being shown. Fewer
/// are made if fewer are needed.
constexpr usize kMostFrames = 5;
/// One is shown while the next is made.
constexpr usize kMostPictures = 2;
/// Synchronized frames between the program and the display, when the display
/// is what holds them up: as many as Windows queues by default. More would
/// only put the answer to a key further away.
constexpr usize kMostAhead = 3;
/// A texture that is not free after this long, in seconds, is not coming back:
/// its command buffer was never committed.
constexpr double kStuck = 2.0;
/// Without a refresh for this long, in seconds, nothing is on a display: the
/// window is hidden or the display asleep.
constexpr double kNoDisplay = 0.1;
/// Pictures on their way to the display at a time. They are shown one after
/// the other: a fourth would keep all that follow back, for good.
constexpr usize kMostOnTheWay = 3;

/// @p format without the sRGB curve, so that brightness is compared, and
/// frames are mixed, as the eye sees them.
MTLPixelFormat without_srgb(MTLPixelFormat format) {
    switch (format) {
        case MTLPixelFormatBGRA8Unorm_sRGB: return MTLPixelFormatBGRA8Unorm;
        case MTLPixelFormatRGBA8Unorm_sRGB: return MTLPixelFormatRGBA8Unorm;
        default: return format;
    }
}

}  // namespace

// =============================================================================
// The display a layer is on
// =============================================================================

}  // namespace vitreo::graphics

API_AVAILABLE(macos(14.0))
@interface VtrRefreshClient : NSObject
@property(nonatomic, copy) void (^refresh)(CADisplayLink*);
- (void)refreshed:(CADisplayLink*)link;
@end

@implementation VtrRefreshClient
- (void)refreshed:(CADisplayLink*)link {
    self.refresh(link);
}
@end

namespace vitreo::graphics {

namespace {

/// Presents at each refresh the way a program without vsync does, which is
/// the shortest way there is: at 120 Hz a picture is on the display 8 ms after
/// the pick in full screen and 21 ms after it in a window. With a
/// CAMetalDisplayLink it takes 40 ms either way.
class API_AVAILABLE(macos(14.0)) LayerScreen final : public PictureScreen {
public:
    LayerScreen(CAMetalLayer* layer, double refreshes_per_second)
        : m_layer(layer),
          m_rate(refreshes_per_second > 0.0 ? refreshes_per_second : 60.0),
          m_client([VtrRefreshClient new]) {
        // The view's own link follows it to another display. A view without a
        // window stands for one of another process.
        id const view = layer.superlayer.delegate;
        if ([view isKindOfClass:[NSView class]] && ((NSView*)view).window != nil) {
            m_link = [(NSView*)view displayLinkWithTarget:m_client selector:@selector(refreshed:)];
        } else {
            m_link = [NSScreen.mainScreen displayLinkWithTarget:m_client selector:@selector(refreshed:)];
        }
        const auto rate = static_cast<float>(m_rate);
        m_link.preferredFrameRateRange = CAFrameRateRangeMake(rate, rate, rate);
    }
    ~LayerScreen() override {
        stop();
        [m_link invalidate];
    }

    void start(std::function<void(const Refresh&)> show) override {
        dispatch_semaphore_t running = dispatch_semaphore_create(0);
        m_client.refresh = ^(CADisplayLink* link) {
          @autoreleasepool {
              refreshed(link.targetTimestamp, show);
          }
        };
        m_thread = std::thread([this, running] {
            pthread_setname_np("vitreo.frame-pacer");
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
            @autoreleasepool {
                m_loop = CFRunLoopGetCurrent();
                [m_link addToRunLoop:NSRunLoop.currentRunLoop forMode:NSDefaultRunLoopMode];
                dispatch_semaphore_signal(running);
                while (!m_done) {
                    @autoreleasepool {
                        // Finished: a loop without sources, which returns at once.
                        if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false) == kCFRunLoopRunFinished) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        }
                    }
                }
                [m_link invalidate];
            }
        });
        dispatch_semaphore_wait(running, DISPATCH_TIME_FOREVER);
    }

    void stop() override {
        if (!m_thread.joinable()) return;
        CFRunLoopPerformBlock(m_loop, kCFRunLoopDefaultMode, ^{
          m_done = true;
          CFRunLoopStop(CFRunLoopGetCurrent());
        });
        CFRunLoopWakeUp(m_loop);
        m_thread.join();
        m_client.refresh = nil;
        m_layer = nil;
    }

    Target target() override {
        m_drawable = [m_layer nextDrawable];
        if (m_drawable == nil) return {};
        auto shown = std::make_shared<std::atomic<double>>(kNotYet);
        [m_drawable addPresentedHandler:^(id<MTLDrawable> drawable) {
          *shown = drawable.presentedTime;
        }];
        m_on_the_way.push_back({CACurrentMediaTime(), std::move(shown)});
        return {(__bridge void*)m_drawable.texture, (__bridge void*)m_drawable};
    }

    double refreshes_per_second() const override { return m_rate; }

private:
    struct Sent {
        double at;
        std::shared_ptr<std::atomic<double>> shown;  ///< 0: never
    };
    static constexpr double kNotYet = -1.0;

    /// @p next: when the display refreshes next.
    void refreshed(double next, const std::function<void(const Refresh&)>& show) {
        const double step = interval(next);
        double now = CACurrentMediaTime();
        if (const double wait = m_pick.wait(next - now); wait > 0.0) {
            std::this_thread::sleep_for(std::chrono::duration<double>(wait));
            now = CACurrentMediaTime();
        }
        std::erase_if(m_on_the_way, [&](const Sent& sent) {
            const double shown = *sent.shown;
            if (shown > 0.0) m_pick.shown(shown - sent.at, step > 0.0 ? step : 1.0 / m_rate);
            return shown != kNotYet || now - sent.at > kNoDisplay;
        });
        if (m_on_the_way.size() >= kMostOnTheWay) return;
        show({now, step});
        m_drawable = nil;
    }

    /// Seconds between two refreshes: the shortest step of the last few. A
    /// refresh the thread missed makes a step twice as long, not shorter.
    double interval(double next) {
        const double step = next - std::exchange(m_last_next, next);
        m_steps[m_step++ % m_steps.size()] = step;
        if (m_step <= m_steps.size()) return 0.0;
        const double shortest = std::ranges::min(m_steps);
        return shortest > 0.001 && shortest < 0.1 ? shortest : 0.0;
    }

    CAMetalLayer* m_layer;
    const double m_rate;
    VtrRefreshClient* m_client;
    CADisplayLink* m_link = nil;
    std::thread m_thread;
    CFRunLoopRef m_loop = nullptr;
    // The thread's own from here on.
    bool m_done = false;
    id<CAMetalDrawable> m_drawable = nil;
    std::vector<Sent> m_on_the_way;
    PickTime m_pick;
    std::array<double, 16> m_steps{};
    usize m_step = 0;
    double m_last_next = 0.0;
};

}  // namespace

std::unique_ptr<PictureScreen> make_layer_screen(void* layer, double refreshes_per_second) {
    if (@available(macOS 14.0, *)) {
        return std::make_unique<LayerScreen>((__bridge CAMetalLayer*)layer, refreshes_per_second);
    }
    return nullptr;
}

// =============================================================================
// The pacer
// =============================================================================

/// A texture and who needs it: the command buffer that writes it, the queue of
/// what is still to be shown, the pair of the next frame, GPU work reading it.
struct MetalFramePacer::Held {
    id<MTLTexture> texture = nil;
    id<MTLTexture> plain = nil;  ///< the same without the sRGB curve
    u64 frame = 0;
    u32 sync_interval = 0;
    u32 users = 0;
};

struct MetalFramePacer::State {
    explicit State(double refreshes_per_second) : pacing(refreshes_per_second) {}

    id<MTLDevice> device = nil;
    MTLPixelFormat format = MTLPixelFormatInvalid;
    /// One for the pictures, one for showing: a frame on time must not wait
    /// behind a picture that takes long.
    id<MTLCommandQueue> making = nil, showing = nil;
    dispatch_queue_t work = nil;  ///< finished frames, in order
    std::unique_ptr<PictureScreen> screen;
    std::mutex screen_mu;         ///< start and stop of the screen
    std::unique_ptr<MetalFrameInterpolator> interpolator;
    std::atomic<u64> luminance_of{0};  ///< the frame it saw last

    std::mutex mu;                ///< everything below
    std::condition_variable freed;
    FramePacing pacing;
    std::vector<std::shared_ptr<Held>> frames, pictures;  ///< all there are, of the present size
    std::vector<std::shared_ptr<Held>> queued, made;      ///< what `pacing` still wants to show
    std::shared_ptr<Held> claimed, previous;
    u64 next_frame = 1;
    u64 last_width = 0, last_height = 0;
    u32 unfinished = 0;           ///< frames the GPU has not finished
    u32 under_way = 0;            ///< pictures the GPU has not finished
    double last_refresh = 0.0;    ///< on the host's clock
    bool started = false, stopped = false;

    [[nodiscard]] std::shared_ptr<Held> new_texture(NSUInteger width, NSUInteger height, MTLTextureUsage usage) const {
        MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                        width:width
                                                                                       height:height
                                                                                    mipmapped:NO];
        desc.usage = usage;
        desc.storageMode = MTLStorageModePrivate;
        auto held = std::make_shared<Held>();
        held->texture = [device newTextureWithDescriptor:desc];
        const MTLPixelFormat plain = without_srgb(format);
        held->plain = plain == format ? held->texture : [held->texture newTextureViewWithPixelFormat:plain];
        return held->texture != nil && held->plain != nil ? held : nullptr;
    }
    /// Let go of what is no longer to be shown.
    void prune() {
        const auto shown = [this](Picture::Kind kind) {
            return [this, kind](const std::shared_ptr<Held>& held) {
                if (pacing.waiting({kind, held->frame})) return false;
                --held->users;
                return true;
            };
        };
        std::erase_if(queued, shown(Picture::Kind::Real));
        std::erase_if(made, shown(Picture::Kind::Generated));
        freed.notify_all();
    }
    void forget_previous() {
        if (previous) --previous->users;
        previous.reset();
    }
};

MetalFramePacer::MetalFramePacer() = default;

MetalFramePacer::~MetalFramePacer() { stop(); }

bool MetalFramePacer::handles(u32 pixel_format) noexcept {
    switch (static_cast<MTLPixelFormat>(pixel_format)) {
        case MTLPixelFormatBGRA8Unorm:
        case MTLPixelFormatBGRA8Unorm_sRGB:
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGBA8Unorm_sRGB:
        case MTLPixelFormatRGB10A2Unorm:
        case MTLPixelFormatBGR10A2Unorm:
            return true;
        default:
            return false;
    }
}

std::shared_ptr<MetalFramePacer> MetalFramePacer::create(void* device_ref, u32 pixel_format,
                                                         std::unique_ptr<PictureScreen> screen) {
    if (device_ref == nullptr || screen == nullptr || !handles(pixel_format)) return nullptr;
    @autoreleasepool {
        id<MTLDevice> device = (__bridge id<MTLDevice>)device_ref;
        const auto format = static_cast<MTLPixelFormat>(pixel_format);
        std::shared_ptr<MetalFramePacer> pacer(new MetalFramePacer());
        pacer->m_state = std::make_unique<State>(screen->refreshes_per_second());
        State& s = *pacer->m_state;
        s.interpolator = MetalFrameInterpolator::create(device_ref, static_cast<u32>(without_srgb(format)));
        if (s.interpolator == nullptr) return nullptr;
        s.device = device;
        s.format = format;
        s.screen = std::move(screen);
        s.making = [device newCommandQueue];
        s.showing = [device newCommandQueue];
        s.making.label = @"vitreo:frame-generation";
        s.showing.label = @"vitreo:frame-pacer";
        s.work = dispatch_queue_create("dev.vitreo.metal.frame-pacer",
                                       dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                                               QOS_CLASS_USER_INTERACTIVE, 0));
        return s.making != nil && s.showing != nil ? pacer : nullptr;
    }
}

void MetalFramePacer::start() {
    State& s = *m_state;
    std::lock_guard<std::mutex> screen(s.screen_mu);
    {
        std::lock_guard<std::mutex> lock(s.mu);
        if (s.started || s.stopped) return;
        s.started = true;
        s.last_refresh = CACurrentMediaTime();
    }
    s.screen->start([pacer = weak_from_this()](const PictureScreen::Refresh& now) {
        if (const auto self = pacer.lock()) self->refresh(now);
    });
}

void MetalFramePacer::stop() {
    if (m_state == nullptr) return;
    State& s = *m_state;
    std::lock_guard<std::mutex> screen(s.screen_mu);
    {
        std::lock_guard<std::mutex> lock(s.mu);
        if (s.stopped) return;
        s.stopped = true;
        s.freed.notify_all();
    }
    if (s.started) s.screen->stop();
    std::lock_guard<std::mutex> lock(s.mu);
    s.pacing = FramePacing(s.screen->refreshes_per_second());
    s.forget_previous();
    s.prune();
}

void* MetalFramePacer::claim(u32 width, u32 height, u32 sync_interval, bool shader_writes) {
    State& s = *m_state;
    // Read by the generator, copied to the display. Without shader writes the
    // GPU keeps the texture compressed, which makes both cheaper.
    const MTLTextureUsage usage =
        MTLTextureUsageShaderRead | (shader_writes ? MTLTextureUsageShaderWrite : MTLTextureUsageUnknown);
    std::unique_lock<std::mutex> lock(s.mu);
    if (s.claimed) --std::exchange(s.claimed, nullptr)->users;  // its frame never came
    if (!s.frames.empty()) {
        const id<MTLTexture> present = s.frames.front()->texture;
        // Those still in use go when they have been shown.
        if (present.width != width || present.height != height || present.usage != usage) s.frames.clear();
    }
    const std::chrono::duration<double> one_refresh(1.0 / s.screen->refreshes_per_second());
    double since = 0.0;
    while (!s.stopped) {
        const bool ahead = sync_interval > 0 && !s.queued.empty() && s.queued.size() + s.unfinished >= kMostAhead;
        if (!ahead) {
            auto free = std::ranges::find(s.frames, 0u, [](const auto& held) { return held->users; });
            if (free == s.frames.end() && s.frames.size() < kMostFrames) {
                if (std::shared_ptr<Held> made = s.new_texture(width, height, usage)) {
                    s.frames.push_back(std::move(made));
                    free = s.frames.end() - 1;
                }
            }
            if (free != s.frames.end()) {
                s.claimed = *free;
                s.claimed->users = 1;
                s.claimed->sync_interval = sync_interval;
                if (since != 0.0) note_display_wait(0, static_cast<u64>((CACurrentMediaTime() - since) * 1e9));
                return (__bridge void*)s.claimed->texture;
            }
        }
        double now = CACurrentMediaTime();
        if (since == 0.0) since = now;
        if (now - since > kStuck) break;
        const bool nothing = s.freed.wait_for(lock, one_refresh) == std::cv_status::timeout;
        now = CACurrentMediaTime();
        if (nothing && now - s.last_refresh > kNoDisplay) {
            // The program goes on at the pace the display would hold it to.
            (void)s.pacing.refresh(s.screen->clock(now));
            s.prune();
        }
    }
    return nullptr;
}

void MetalFramePacer::submit(void* command_buffer) {
    State& s = *m_state;
    std::shared_ptr<Held> held;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        held = std::exchange(s.claimed, nullptr);
        if (held == nullptr) return;
        held->frame = s.next_frame++;
        ++s.unfinished;
    }
    const std::shared_ptr<MetalFramePacer> self = shared_from_this();
    // Off Metal's thread at once: the program's own completions come after.
    [(__bridge id<MTLCommandBuffer>)command_buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
      const double ended = done.GPUEndTime;
      const bool completed = done.status == MTLCommandBufferStatusCompleted;
      dispatch_async(self->m_state->work, ^{
        self->frame_finished(held, ended, completed);
      });
    }];
}

void MetalFramePacer::frame_finished(const std::shared_ptr<Held>& later, double ended, bool completed) {
    State& s = *m_state;
    std::shared_ptr<Held> earlier, picture;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        --s.unfinished;
        if (s.stopped || !completed) {
            // Not shown, and nothing is made from it.
            --later->users;
            s.forget_previous();
            s.last_width = 0;
            s.freed.notify_all();
            return;
        }
        const u64 width = later->texture.width, height = later->texture.height;
        const bool comparable = s.last_width == width && s.last_height == height &&
                                MetalFrameInterpolator::handles(static_cast<u32>(width), static_cast<u32>(height));
        s.last_width = width;
        s.last_height = height;
        const double at = s.screen->clock(ended);
        const bool wanted = s.pacing.finished(later->frame, at, later->sync_interval, comparable);
        s.queued.push_back(later);
        if (wanted && s.previous && s.under_way < kMostPictures) {
            if (!s.pictures.empty() && (s.pictures.front()->texture.width != width ||
                                        s.pictures.front()->texture.height != height)) {
                s.pictures.clear();
            }
            const auto free = std::ranges::find(s.pictures, 0u, [](const auto& held) { return held->users; });
            if (free != s.pictures.end()) {
                picture = *free;
            } else if (s.pictures.size() < kMostPictures) {
                picture = s.new_texture(width, height, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
                if (picture) s.pictures.push_back(picture);
            }
        }
        if (picture) {
            earlier = s.previous;
            ++earlier->users;
            ++later->users;
            picture->users = 1;
            picture->frame = later->frame;
            ++s.under_way;
        } else if (wanted) {
            s.pacing.generated(later->frame, at, FramePacing::Outcome::Cut);
        }
        // Kept for the next pair only while there are pairs.
        s.forget_previous();
        if (s.pacing.active()) {
            s.previous = later;
            ++later->users;
        }
        s.prune();
    }
    if (picture) make(earlier, later, picture);
}

void MetalFramePacer::make(std::shared_ptr<Held> earlier, std::shared_ptr<Held> later,
                           std::shared_ptr<Held> picture) {
    State& s = *m_state;
    @autoreleasepool {
        const auto width = static_cast<u32>(later->texture.width), height = static_cast<u32>(later->texture.height);
        const auto slot = static_cast<u32>(later->frame % MetalFrameInterpolator::kSlots);
        const std::shared_ptr<MetalFramePacer> self = shared_from_this();
        const auto done = ^(bool completed, double ended) {
          State& state = *self->m_state;
          FramePacing::Outcome outcome = FramePacing::Outcome::Failed;
          if (completed) {
              const MetalFrameInterpolator::Findings findings = state.interpolator->findings(slot);
              outcome = findings.identical() ? FramePacing::Outcome::Identical
                        : findings.made      ? FramePacing::Outcome::Made
                                             : FramePacing::Outcome::Cut;
          }
          // What a command buffer that failed left behind is no luminance.
          if (!completed) state.luminance_of = 0;
          std::lock_guard<std::mutex> lock(state.mu);
          --state.under_way;
          --earlier->users;
          --later->users;
          state.pacing.generated(later->frame, state.screen->clock(ended), outcome);
          state.made.push_back(picture);
          state.prune();
        };
        // A new size: the generator's own textures go, so nothing may use them.
        bool idle = false;
        {
            std::lock_guard<std::mutex> lock(s.mu);
            idle = s.under_way == 1;
        }
        if (!s.interpolator->is_for(width, height)) {
            s.luminance_of = 0;
            if (!idle || !s.interpolator->resize(width, height)) {
                done(false, CACurrentMediaTime());
                return;
            }
        }
        id<MTLCommandBuffer> commands = [s.making commandBuffer];
        s.interpolator->encode((__bridge void*)commands, (__bridge void*)earlier->plain, (__bridge void*)later->plain,
                               (__bridge void*)picture->plain, s.luminance_of == earlier->frame, slot);
        s.luminance_of = later->frame;
        [commands addCompletedHandler:^(id<MTLCommandBuffer> ran) {
          done(ran.status == MTLCommandBufferStatusCompleted, ran.GPUEndTime);
        }];
        gpu_watch::track_and_commit((__bridge void*)commands, gpu_watch::Summary("vitreo:frame-generation"), {});
    }
}

void MetalFramePacer::refresh(const PictureScreen::Refresh& now) {
    State& s = *m_state;
    std::shared_ptr<Held> shown;
    Picture picture;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        s.last_refresh = CACurrentMediaTime();
        picture = s.pacing.refresh(now.at, now.interval);
        if (picture.kind != Picture::Kind::None) {
            const auto& from = picture.kind == Picture::Kind::Real ? s.queued : s.made;
            const auto found = std::ranges::find(from, picture.frame, [](const auto& held) { return held->frame; });
            if (found != from.end()) {
                shown = *found;
                ++shown->users;
            }
        }
        s.prune();
    }
    if (shown == nullptr) return;
    const std::shared_ptr<MetalFramePacer> self = shared_from_this();
    const auto done = ^{
      std::lock_guard<std::mutex> lock(self->m_state->mu);
      --shown->users;
      self->m_state->freed.notify_all();
    };
    @autoreleasepool {
        const PictureScreen::Target target = s.screen->target();
        id<MTLTexture> const into = (__bridge id<MTLTexture>)target.texture;
        if (into == nil) {
            done();
            return;
        }
        id<MTLCommandBuffer> commands = [s.showing commandBuffer];
        id<MTLBlitCommandEncoder> copy = [commands blitCommandEncoder];
        [copy copyFromTexture:shown->texture
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(std::min(shown->texture.width, into.width),
                                          std::min(shown->texture.height, into.height), 1)
                    toTexture:into
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [copy endEncoding];
        if (target.drawable != nullptr) [commands presentDrawable:(__bridge id<MTLDrawable>)target.drawable];
        [commands addCompletedHandler:^(id<MTLCommandBuffer>) {
          done();
        }];
        gpu_watch::track_and_commit((__bridge void*)commands, gpu_watch::Summary("vitreo:frame-pacer"), {});
    }
    note_shown_picture(picture.kind == Picture::Kind::Generated);
}

usize MetalFramePacer::textures() const {
    std::lock_guard<std::mutex> lock(m_state->mu);
    return m_state->frames.size() + m_state->pictures.size();
}

}  // namespace vitreo::graphics
