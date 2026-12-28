// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_swapchain.mm
/// @brief CAMetalLayer swapchain -- Objective-C++ implementation

#import <Metal/Metal.h>
#import <QuartzCore/CAAnimation.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CAShapeLayer.h>
#import <QuartzCore/CATransaction.h>
#import <AppKit/NSView.h>
#import <AppKit/NSWindow.h>
#import <AppKit/NSScreen.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <dispatch/dispatch.h>
#import <pthread.h>
#include <cstdlib>
#include "graphics/metal/graphics_metal_switches.hpp"
#include "metal_swapchain.hpp"

#include "metal_command.hpp"
#include "metal_frame_pacer.hpp"
#include "metal_submit_queue.hpp"
#include "metal_device.hpp"
#include "graphics/common/frame_generation.hpp"
#include "graphics/common/surface_presenter.hpp"
#include "graphics/common/present_rate.hpp"
#include "windowing/messages/input_latency.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>

using namespace vitreo;

namespace vitreo::graphics {
namespace {

void run_on_main_sync(dispatch_block_t block) {
    if (pthread_main_np() != 0) {
        block();
    } else {
        dispatch_sync(dispatch_get_main_queue(), block);
    }
}

} // namespace

namespace {

/// Display-sync override for diagnosing presentation tearing.
///
/// D3DPRESENT_INTERVAL_IMMEDIATE means "do not wait for vblank", and Vitreo
/// maps it straight to displaySyncEnabled=NO. That is a literal reading, but
/// Vitreo never gives a guest a true exclusive-fullscreen scanout: presentation
/// is always a composited CAMetalLayer. Presenting a half-drawn frame into a
/// compositor tears, and a torn frame reads as horizontal shearing whenever the
/// camera pans -- which no Windows user of the same title would see, because
/// modern Windows composites even "fullscreen" D3D9 titles through DWM.
///
/// VITREO_VSYNC=1 forces sync on, =0 forces it off, unset keeps the guest's
/// request.
[[nodiscard]] bool resolve_vsync(bool requested) {
    const char* env = switches::graphics_metal::vsync.read_now();
    if (env == nullptr || env[0] == '\0') return requested;
    return env[0] != '0';
}

/// Highest refresh among attached screens: a window can be dragged to any of
/// them, and capping a 240 Hz panel at a 60 Hz sibling's rate is wrong.
///
/// Queried directly, never through run_on_main_sync. This runs inside
/// present(), which the guest calls from its own threads; a hop to the main
/// thread here deadlocks whenever the main thread is waiting on that guest.
/// CocoaBridge::get_all_monitor_info reads NSScreen off the main thread for
/// the same reason.
[[nodiscard]] double highest_refresh_rate() {
    double hz = 0.0;
    @autoreleasepool {
        for (NSScreen* screen in [NSScreen screens]) {
            if ([screen respondsToSelector:@selector(maximumFramesPerSecond)]) {
                hz = std::max(hz, static_cast<double>([screen maximumFramesPerSecond]));
            }
        }
    }
    return hz > 0.0 ? hz : 60.0;  // headless / pre-AppKit
}

} // namespace

bool metal_layer_supports_pixel_format(u32 pixel_format) {
    // CAMetalLayer.pixelFormat throws CAMetalLayerInvalid (an uncaught
    // NSException that takes the host process down) for anything but these.
    // Apple's documented set is the BGRA8 / RGBA16Float / 10-bit and XR
    // formats; RGBA8 (70, 71) is also accepted -- all measured on macOS 26
    // by assigning each MTLPixelFormat to a fresh layer.
    switch (static_cast<MTLPixelFormat>(pixel_format)) {
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatBGR10A2Unorm:
    case MTLPixelFormatBGR10_XR:
    case MTLPixelFormatBGR10_XR_sRGB:
    case MTLPixelFormatBGRA10_XR:
    case MTLPixelFormatBGRA10_XR_sRGB:
        return true;
    default:
        return false;
    }
}

MetalSwapchain::MetalSwapchain(const SwapchainDesc& desc)
    : m_opaque(desc.opaque)
    , m_vsync(desc.vsync)
    , m_width(desc.width)
    , m_height(desc.height)
    , m_pixel_format(desc.pixel_format) {
    m_acquire_queue = (__bridge_retained void*)dispatch_queue_create(
        "dev.vitreo.metal.drawable", DISPATCH_QUEUE_SERIAL);
    m_refit_target->swapchain = this;
    // Refuse, never throw: the caller sees an invalid swapchain.
    if (!metal_layer_supports_pixel_format(desc.pixel_format)) {
        std::fprintf(stderr,
                     "[swapchain] ERROR: MTLPixelFormat %u cannot back a "
                     "CAMetalLayer\n",
                     desc.pixel_format);
        return;
    }
    // CAMetalLayer silently drops a drawableSize past the device limit
    // (it reads back as 0x0) and every drawable is then empty.
    if (desc.width == 0 || desc.height == 0 || desc.width > 16384 ||
        desc.height > 16384) {
        std::fprintf(stderr,
                     "[swapchain] ERROR: drawable size %ux%u outside "
                     "1..16384\n",
                     desc.width, desc.height);
        return;
    }
    run_on_main_sync(^{
      @autoreleasepool {
        NSView* view = (__bridge NSView*)desc.ns_view;
        if (!view) {
            std::fprintf(stderr, "[swapchain] ERROR: null NSView\n");
            return;
        }

        id<MTLDevice> device = (__bridge id<MTLDevice>)desc.device;
        if (!device) {
            std::fprintf(stderr, "[swapchain] ERROR: null Metal device\n");
            return;
        }

        CAMetalLayer* layer = [CAMetalLayer layer];
        layer.device              = device;
        layer.pixelFormat         = static_cast<MTLPixelFormat>(desc.pixel_format);
        layer.framebufferOnly     = desc.framebuffer_only ? YES : NO;
        layer.maximumDrawableCount = desc.buffer_count;
        layer.drawableSize        = CGSizeMake(desc.width, desc.height);
        // Guest surfaces are addressed in logical pixels (e.g. 640x480). Keep
        // the layer's backing scale at 1 so drawableSize stays equal to the
        // guest mode and mouse mapping does not see a Retina-sized surface.
        layer.contentsScale       = 1.0;
        layer.displaySyncEnabled  = resolve_vsync(desc.vsync) ? YES : NO;
        // Learn DXGI_ALPHA_MODE_PREMULTIPLIED: colour is scaled by alpha and
        // composited with source-over. An opaque CAMetalLayer (the default)
        // plus a black host plate turns a transparent composition surface
        // into a solid black window -- the same class of bug as creating a
        // WS_EX_LAYERED HWND opaque.
        layer.opaque              = desc.opaque ? YES : NO;
        // D3D9/DXGI 8-bit UNORM backbuffers are sRGB-encoded. The default
        // CAMetalLayer color space follows the display (often linear or P3),
        // so AppKit encodes those bytes again and the frame looks too dark.
        {
            CGColorSpaceRef srgb =
                CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            layer.colorspace = srgb;
            if (srgb) CGColorSpaceRelease(srgb);
        }
        // Default linear; update_layer_frame switches to nearest only when
        // the aspect-fit scale is an exact integer (VITREO_INTEGER_SCALE=1).
        layer.magnificationFilter = kCAFilterLinear;
        layer.minificationFilter  = kCAFilterLinear;
        layer.actions             = @{ @"frame": [NSNull null],
                           @"bounds": [NSNull null],
                           @"position": [NSNull null] };

        [view setWantsLayer:YES];
        CALayer* host_layer = [view layer];
        // Reset / CreateDevice builds a new CAMetalLayer. A leftover layer
        // from the previous swapchain sits on top and presents as a black
        // (or stale-sized) plate. A composition layer is one rectangle on
        // a shared view: sibling CAMetalLayers belong to other swapchains
        // and stay. Destroy still removes only this swapchain's layer.
        if (!desc.preserve_sibling_metal_layers) {
            NSArray<CALayer*>* existing = [host_layer.sublayers copy];
            for (CALayer* sub in existing) {
                if ([sub isKindOfClass:[CAMetalLayer class]]) {
                    [sub removeFromSuperlayer];
                }
            }
        }
        // VtrMetalView is flipped (Win32 Y-down). Match the host layer so
        // sublayer frames share that space -- otherwise aspect-fit Y origins
        // are interpreted from the bottom and mouse hit-tests skew vertically.
        host_layer.geometryFlipped = [view isFlipped];
        host_layer.opaque = desc.opaque ? YES : NO;
        host_layer.backgroundColor = desc.opaque
            ? CGColorGetConstantColor(kCGColorBlack)
            : CGColorGetConstantColor(kCGColorClear);
        host_layer.actions = @{ @"sublayers": [NSNull null],
                    @"backgroundColor": [NSNull null] };
        [host_layer addSublayer:layer];

        m_layer = (__bridge_retained void*)layer;

        // CAMetalLayer defaults to a zero frame. Aspect-fit into the host
        // view now; Present refreshes this again once AppKit has real bounds.
        {
            // A view with no NSWindow is a detached presentation target: the
            // out-of-process swapchain case, where CocoaBridge hands back an
            // orphan VtrMetalView because the HWND belongs to another process
            // and the presenter transports its pixels to the owner. AppKit
            // never lays such a view out, so the "Present refreshes this once
            // AppKit has real bounds" note below does not apply to it -- its
            // bounds keep whatever the orphan was constructed with (800x600)
            // and every frame is aspect-fit down into that. A 1280x800 client
            // would render into an 800x500 layer that way, which reaches the
            // owner as a black content area.
            //
            // An offscreen target has no layout authority, so the swapchain's
            // own size is the only meaningful bounds for it.
            if ([view window] == nil) {
                const NSRect want = NSMakeRect(0, 0,
                                               static_cast<CGFloat>(desc.width),
                                               static_cast<CGFloat>(desc.height));
                if (!NSEqualRects([view frame], want)) {
                    [view setFrame:want];
                }
            }
            const NSRect bounds = [view bounds];
            const PresentationRect fitted = aspect_fit_rect(
                desc.width, desc.height, bounds.size.width, bounds.size.height);
            layer.frame = CGRectMake(fitted.x, fitted.y,
                                     fitted.width, fitted.height);
            const bool integer = presentation_scale_is_integer(
                desc.width, desc.height, fitted);
            layer.magnificationFilter =
                integer ? kCAFilterNearest : kCAFilterLinear;
            layer.minificationFilter = layer.magnificationFilter;
            if (fitted.width >= 1.0 && fitted.height >= 1.0) {
                m_fitted_guest_w.store(desc.width, std::memory_order_relaxed);
                m_fitted_guest_h.store(desc.height, std::memory_order_relaxed);
                m_layer_frame_ready.store(true, std::memory_order_release);
            }
        }

        std::fprintf(stderr,
            "[swapchain] created %ux%u  fmt=%u  bufs=%u  vsync=%s  "
            "fb_only=%d  layer_frame=%.0fx%.0f view_bounds=%.0fx%.0f\n",
            desc.width, desc.height,
            desc.pixel_format, desc.buffer_count,
            resolve_vsync(desc.vsync) ? "on" : "off",
            desc.framebuffer_only ? 1 : 0,
            layer.frame.size.width, layer.frame.size.height,
            [view bounds].size.width, [view bounds].size.height);
      }
    });
}

MetalSwapchain::~MetalSwapchain() {
    // A layer refit still queued on the main queue finds no swapchain.
    {
        std::lock_guard<std::mutex> lock(m_refit_target->mutex);
        m_refit_target->swapchain = nullptr;
    }
    // No new acquire after this point (start_drawable_acquire checks it
    // under the same lock it enqueues under), so the queue drain below is
    // the last block that can reach this object.
    {
        std::lock_guard<std::mutex> lock(m_drawable_mu);
        m_closing = true;
    }
    // Wake a worker blocked on a deferred blit before waiting for it. The
    // acquire queue is synced below, after the worker has left present.
    abandon_blits();
    // The same for one that waits for a texture of the pacer's. The display
    // link lets go of the layer here.
    std::shared_ptr<MetalFramePacer> pacer;
    {
        std::lock_guard<std::mutex> lock(m_pacer_mu);
        m_pacer_closed = true;
        pacer = m_pacer;
    }
    if (pacer) pacer->stop();
    // Present staging is owned per swapchain (DXGI: back buffers belong to the
    // swap chain). Release ours before the object goes away.
    MetalSubmitQueue::instance().forget_swapchain(this);
    if (m_acquire_queue) {
        dispatch_sync((__bridge dispatch_queue_t)m_acquire_queue, ^{});
    }
    run_on_main_sync(^{
      @autoreleasepool {
        if (m_current_drawable) {
            CFRelease(m_current_drawable);
            m_current_drawable = nullptr;
        }
        if (m_pending_drawable) {
            CFRelease(m_pending_drawable);
            m_pending_drawable = nullptr;
        }
        if (m_layer) {
            CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
            direct_display_restore(m_direct_display, m_layer);
            if (m_heartbeat != nullptr) {
                [(__bridge_transfer CALayer*)std::exchange(m_heartbeat, nullptr) removeFromSuperlayer];
            }
            [layer removeFromSuperlayer];
            CFRelease(m_layer);
            m_layer = nullptr;
        }
      }
    });
    if (m_acquire_queue) {
        CFRelease(m_acquire_queue);
        m_acquire_queue = nullptr;
    }
}

void MetalSwapchain::apply_layer_frame_on_main() {
    apply_layer_frame_on_main_impl();
    // After every refit: the layer now has its final frame for this window
    // geometry (graphics/common/direct_display.hpp, VITREO_DIRECT_DISPLAY).
    if (m_layer != nullptr) {
        direct_display_update(m_direct_display, m_layer, m_composition_mode,
                              placement().active);
        update_heartbeat_on_main();
    }
}

void MetalSwapchain::apply_layer_frame_on_main_impl() {
    CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
    if (!layer || !layer.superlayer) return;
    if (m_composition_mode) return;
    NSView* view = (NSView*)[layer.superlayer delegate];
    if (!view) return;
    const NSRect bounds = [view bounds];
    if (bounds.size.width < 1.0 || bounds.size.height < 1.0) return;
    if (const Placement placed = placement(); placed.active) {
        // A blit present into a client rectangle: the client area maps
        // onto the view's bounds; the layer covers exactly the rectangle,
        // stretched from the source region the drawable holds.
        const CGFloat sx = bounds.size.width / static_cast<CGFloat>(placed.client_width);
        const CGFloat sy = bounds.size.height / static_cast<CGFloat>(placed.client_height);
        const CGRect frame = CGRectMake(placed.x * sx, placed.y * sy,
                                        placed.width * sx, placed.height * sy);
        if (!CGRectEqualToRect(layer.frame, frame) ||
            layer.magnificationFilter != kCAFilterLinear) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            layer.frame = frame;
            layer.magnificationFilter = kCAFilterLinear;
            layer.minificationFilter = kCAFilterLinear;
            [CATransaction commit];
        }
        m_fitted_guest_w.store(m_width, std::memory_order_relaxed);
        m_fitted_guest_h.store(m_height, std::memory_order_relaxed);
        m_layer_frame_ready.store(true, std::memory_order_release);
        return;
    }
    const PresentationRect fitted = aspect_fit_rect(
        m_width, m_height, bounds.size.width, bounds.size.height);
    const CGRect frame = CGRectMake(fitted.x, fitted.y,
                                    fitted.width, fitted.height);
    const bool integer =
        presentation_scale_is_integer(m_width, m_height, fitted);
    const CALayerContentsFilter filter =
        integer ? kCAFilterNearest : kCAFilterLinear;
    const bool frame_changed = !CGRectEqualToRect(layer.frame, frame);
    const bool filter_changed = layer.magnificationFilter != filter;
    if (frame_changed || filter_changed) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        layer.frame = frame;
        layer.magnificationFilter = filter;
        layer.minificationFilter = filter;
        [CATransaction commit];
        VITREO_TRACE("[swapchain] refit layer %.0fx%.0f%+.0f%+.0f view=%.0fx%.0f "
                     "window=%.0fx%.0f guest=%ux%u\n",
                     frame.size.width, frame.size.height, frame.origin.x,
                     frame.origin.y, bounds.size.width, bounds.size.height,
                     view.window ? view.window.frame.size.width : 0.0,
                     view.window ? view.window.frame.size.height : 0.0,
                     m_width, m_height);
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr,
                "[swapchain] layer_frame fitted to %.0fx%.0f+%.0f+%.0f "
                "(view %.0fx%.0f, guest %ux%u, filter=%s)\n",
                frame.size.width, frame.size.height, frame.origin.x,
                frame.origin.y, bounds.size.width, bounds.size.height,
                m_width, m_height, integer ? "nearest" : "linear");
        }
    }
    m_fitted_guest_w.store(m_width, std::memory_order_relaxed);
    m_fitted_guest_h.store(m_height, std::memory_order_relaxed);
    m_layer_frame_ready.store(true, std::memory_order_release);
}

void MetalSwapchain::queue_async_layer_refit() {
    // A vsync-off load loop can Present thousands of times per second.
    // Refitting every frame floods the main queue and the layer stays
    // correct after the first fit; a host resize / exclusive fullscreen
    // still applies within one 100 ms slice.
    const u64 now_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const u64 last_ns = m_last_async_refit_ns.load(std::memory_order_relaxed);
    constexpr u64 kMinRefitNs = 100000000ull;
    if (last_ns != 0 && now_ns - last_ns < kMinRefitNs) {
        return;
    }
    bool expected = false;
    if (!m_layer_refit_queued.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
        return;
    }
    m_last_async_refit_ns.store(now_ns, std::memory_order_relaxed);
    // The block holds the target, not the swapchain: a swapchain destroyed
    // on the main thread before the block runs (its teardown does not drain
    // the main queue there) leaves it a cleared target.
    std::shared_ptr<RefitTarget> target = m_refit_target;
    dispatch_async(dispatch_get_main_queue(), ^{
      @autoreleasepool {
        std::lock_guard<std::mutex> lock(target->mutex);
        if (MetalSwapchain* self = target->swapchain) {
            self->apply_layer_frame_on_main();
            self->m_layer_refit_queued.store(false, std::memory_order_release);
        }
      }
    });
}

void MetalSwapchain::update_layer_frame() {
    // AppKit geometry must be touched on the main thread. D3D9 Present often
    // arrives from the guest/JIT thread; DirectDraw's presenter already gated
    // on [NSThread isMainThread], which left D3D9's CAMetalLayer at {0,0,0,0}
    // over a black host layer (black window with Present still succeeding).
    //
    // Learn D3DPRESENT: a loading loop presents every frame with a static
    // window. dispatch_sync to AppKit on each Present parks the guest behind
    // CFRunLoop. After one successful fit, only a guest-mode change waits;
    // a host resize is applied asynchronously.
    if (m_composition_mode) return;
    if (m_layer_frame_ready.load(std::memory_order_acquire) &&
        m_fitted_guest_w.load(std::memory_order_relaxed) == m_width &&
        m_fitted_guest_h.load(std::memory_order_relaxed) == m_height) {
        // Guest mode is unchanged, but exclusive fullscreen / a host
        // resize still grows the NSView. Refit off the Present thread,
        // at most every 100 ms, so a vsync-off load loop cannot flood
        // the main queue.
        queue_async_layer_refit();
        return;
    }
    run_on_main_sync(^{
      @autoreleasepool {
        apply_layer_frame_on_main();
      }
    });
}

bool MetalSwapchain::configure_composition_layer(
    const BackendCompositionLayerDesc& desc) {
    if (m_layer == nullptr) return false;
    __block bool configured = false;
    run_on_main_sync(^{
      @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
        if (layer == nil || layer.superlayer == nil) return;
        NSView* view = (NSView*)[layer.superlayer delegate];
        NSView* parent = [view superview];
        if (view != nil && parent != nil) {
            [parent addSubview:view
                    positioned:desc.above_window_children
                        ? NSWindowAbove
                        : NSWindowBelow
                    relativeTo:nil];
        }
        const auto& m = desc.transform;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        m_composition_mode = true;
        layer.anchorPoint = CGPointMake(0.0, 0.0);
        layer.bounds = CGRectMake(0.0, 0.0, m_width, m_height);
        layer.position = CGPointZero;
        layer.affineTransform = CGAffineTransformMake(
            m[0], m[1], m[2], m[3], m[4], m[5]);
        layer.zPosition = desc.z_order;
        const CALayerContentsFilter filter =
            desc.interpolation == BackendFilter::Nearest
                ? kCAFilterNearest : kCAFilterLinear;
        layer.magnificationFilter = filter;
        layer.minificationFilter = filter;
        if (desc.has_clip_rect) {
            const auto& clip = desc.clip_rect;
            CAShapeLayer* mask = [CAShapeLayer layer];
            mask.frame = layer.bounds;
            const CGRect rect = CGRectMake(
                clip[0], clip[1],
                std::max(0.0f, clip[2] - clip[0]),
                std::max(0.0f, clip[3] - clip[1]));
            CGPathRef path = CGPathCreateWithRect(rect, nullptr);
            mask.path = path;
            CGPathRelease(path);
            mask.fillColor = CGColorGetConstantColor(kCGColorBlack);
            layer.mask = mask;
        } else {
            layer.mask = nil;
        }
        [CATransaction commit];
        configured = true;
      }
    });
    return configured;
}

void MetalSwapchain::abandon_blits() {
    std::vector<LayerBlit> dropped;
    {
        std::lock_guard<std::mutex> lock(m_drawable_mu);
        dropped.swap(m_blits);
        for (LayerBlit& blit : dropped) {
            if (blit.held != nullptr) *blit.held = 0;
        }
        m_drawable_cv.notify_all();
    }
    release_blits(dropped);
}

void MetalSwapchain::release_blits(const std::vector<LayerBlit>& blits) {
    for (const LayerBlit& blit : blits) {
        if (blit.src != nullptr) CFRelease(blit.src);
    }
}

std::vector<MetalSwapchain::LayerBlit>
MetalSwapchain::take_immediate_blits_locked() {
    // An immediate frame (VK_PRESENT_MODE_IMMEDIATE_KHR, DXGI SyncInterval 0,
    // D3DPRESENT_INTERVAL_IMMEDIATE) is shown at once or not at all: Learn
    // IDXGISwapChain::Present, interval 0, "discard this frame if a newer
    // frame is queued". A synchronized frame keeps its place.
    std::vector<LayerBlit> taken;
    for (auto it = m_blits.begin(); it != m_blits.end();) {
        if (it->sync_interval != 0) {
            ++it;
            continue;
        }
        if (it->held != nullptr) *it->held = 0;
        taken.push_back(*it);
        it = m_blits.erase(it);
    }
    if (!taken.empty()) m_drawable_cv.notify_all();
    return taken;
}

void MetalSwapchain::claim_staging(u8* held) {
    if (held == nullptr) return;
    std::vector<LayerBlit> replaced;
    u64 waited_ns = 0;
    {
        std::unique_lock<std::mutex> lock(m_drawable_mu);
        if (*held != 0) replaced = take_immediate_blits_locked();
        if (*held != 0) {
            const u64 from = present_clock_ns();
            m_drawable_cv.wait(lock, [&] { return *held == 0; });
            waited_ns = present_clock_ns() - from;
        }
    }
    release_blits(replaced);
    note_display_wait(replaced.size(), waited_ns);
}

void MetalSwapchain::wait_for_blit_slot() {
    const u64 from = present_clock_ns();
    {
        std::unique_lock<std::mutex> lock(m_drawable_mu);
        m_drawable_cv.wait(lock, [&] { return m_blits.size() < 2; });
    }
    note_display_wait(0, present_clock_ns() - from);
}

void MetalSwapchain::note_acquired_drawable(void* drawable) {
    {
        std::lock_guard<std::mutex> lock(m_drawable_mu);
        if (m_pending_drawable != nullptr) {
            CFRelease(m_pending_drawable);
            m_pending_drawable = nullptr;
        }
        m_pending_drawable = drawable;
        m_acquire_in_flight = false;
        m_drawable_cv.notify_all();
    }
    if (drawable == nullptr) {
        // nextDrawable gave up (after a second: a hidden window, a display
        // asleep). The frames that waited for it cannot be shown, and nothing
        // asks again while the encode thread waits for their textures.
        abandon_blits();
        return;
    }
    pump_blits();
}

void MetalSwapchain::pump_blits() {
    std::lock_guard<std::mutex> commit(m_blit_commit_mu);
    for (;;) {
        LayerBlit blit{};
        void* drawable = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_drawable_mu);
            if (m_blits.empty() || m_pending_drawable == nullptr) return;
            drawable = m_pending_drawable;
            m_pending_drawable = nullptr;
            blit = m_blits.front();
            m_blits.erase(m_blits.begin());
            m_drawable_cv.notify_all();
        }
        commit_layer_blit(drawable, blit);
    }
}

void MetalSwapchain::commit_layer_blit(void* drawable, LayerBlit blit) {
    @autoreleasepool {
        // The drawable stays this function's: m_current_drawable is the
        // guest present thread's, and this runs on whichever thread pumped
        // (often the acquire queue, concurrently with next_drawable). Sharing
        // it released another thread's drawable, or CFRelease(NULL) -- the
        // SIGTRAP in CoreFoundation the swap-chain probe's present hit.
        void* queue = blit.queue;
        id<CAMetalDrawable> metal =
            (__bridge id<CAMetalDrawable>)drawable;
        const u32 dest_w =
            metal != nil ? static_cast<u32>(metal.texture.width) : 0u;
        const u32 dest_h =
            metal != nil ? static_cast<u32>(metal.texture.height) : 0u;
        const u32 blit_w = std::min(blit.width, dest_w);
        const u32 blit_h = std::min(blit.height, dest_h);
        if (queue != nullptr && blit.src != nullptr && metal != nil &&
            blit_w > 0 && blit_h > 0) {
            MetalCommandRecorder recorder(queue);
            recorder.ensure_begun();
            recorder.blit_copy_texture(
                blit.src, (__bridge void*)metal.texture, blit_w, blit_h);
            present_drawable(drawable, recorder.command_buffer(),
                             blit.sync_interval);
            recorder.commit();
        }
        if (drawable != nullptr) CFRelease(drawable);
    }
    if (blit.src != nullptr) CFRelease(blit.src);
    {
        std::lock_guard<std::mutex> lock(m_drawable_mu);
        if (blit.held != nullptr) *blit.held = 0;
        m_drawable_cv.notify_all();
    }
}

bool MetalSwapchain::enqueue_layer_blit(void* src, u32 width, u32 height,
                                        u32 sync_interval, u8* held, void* queue) {
    if (src == nullptr || held == nullptr) return false;
    std::vector<LayerBlit> replaced;
    {
        std::lock_guard<std::mutex> lock(m_drawable_mu);
        replaced = take_immediate_blits_locked();
        if (m_blits.size() >= 2) {
            release_blits(replaced);
            return false;
        }
        *held = 1;
        CFRetain(src);
        m_blits.push_back(
            LayerBlit{src, width, height, sync_interval, held, queue});
    }
    release_blits(replaced);
    note_display_wait(replaced.size(), 0);
    pump_blits();
    start_drawable_acquire();
    return true;
}

void MetalSwapchain::start_drawable_acquire() {
    CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
    if (layer == nullptr) return;
    // Enqueued while holding the lock the destructor marks m_closing under:
    // a block is either ahead of the destructor's drain or never queued. A
    // block queued after that drain would run note_acquired_drawable on a freed
    // object, where std::mutex::lock can throw and end the process.
    std::lock_guard<std::mutex> lock(m_drawable_mu);
    // Closing, not ours to ask, already have one waiting, or already asking
    // for one.
    if (m_closing || m_paced || m_pending_drawable != nullptr || m_acquire_in_flight) {
        return;
    }
    m_acquire_in_flight = true;
    dispatch_queue_t queue = (__bridge dispatch_queue_t)m_acquire_queue;
    if (queue == nullptr) {
        queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    }
    dispatch_async(queue, ^{
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        note_acquired_drawable(
            drawable != nil ? (__bridge_retained void*)drawable : nullptr);
    });
}

void* MetalSwapchain::next_drawable() {
    @autoreleasepool {
        if (m_current_drawable) {
            CFRelease(m_current_drawable);
            m_current_drawable = nullptr;
        }

        CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
        if (!layer) {
            return nullptr;
        }

        auto take_pending = [this]() -> void* {
            std::lock_guard<std::mutex> lock(m_drawable_mu);
            void* pending = m_pending_drawable;
            m_pending_drawable = nullptr;
            return pending;
        };

        // nextDrawable waits for CA to recycle a drawable. That recycle needs
        // the main CFRunLoop. D3D9 Present often runs on the AppKit thread, so
        // blocking inside nextDrawable starves the guest. Acquire off-main.
        // INTERVAL_IMMEDIATE: drain pending sources (timeout 0) and skip the
        // frame if no drawable is ready. INTERVAL_ONE may wait one refresh.
        // Off the main thread, take a drawable only when one is already
        // pending. Waiting here parks the present worker inside nextDrawable,
        // and that wait backs up the guest's submit. The next frame is primed
        // from present() via start_drawable_acquire.
        if (pthread_main_np() == 0) {
            if (void* pending = take_pending()) {
                m_current_drawable = pending;
                return pending;
            }
            // One acquire at a time, never after the destructor started
            // (start_drawable_acquire).
            start_drawable_acquire();
            vitreo::graphics::note_drawable_skip();
            return nullptr;
        }
        if (pthread_main_np() != 0) {
            if (void* pending = take_pending()) {
                m_current_drawable = pending;
                return pending;
            }

            // One acquire at a time, never after the destructor started
            // (start_drawable_acquire).
            start_drawable_acquire();

            // Drain already-queued sources so CA can recycle a drawable.
            // Timeout 0: do not park the guest here. Learn D3DPRESENT
            // INTERVAL_IMMEDIATE presents without waiting for refresh;
            // a missed drawable is a skipped frame (caller returns D3D_OK).
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true);
            if (void* pending = take_pending()) {
                m_current_drawable = pending;
                return pending;
            }
            if (layer.displaySyncEnabled) {
                // INTERVAL_ONE: block at most one refresh for the recycle.
                const CFTimeInterval deadline =
                    CFAbsoluteTimeGetCurrent() + 0.016;
                while (CFAbsoluteTimeGetCurrent() < deadline) {
                    if (void* pending = take_pending()) {
                        m_current_drawable = pending;
                        return pending;
                    }
                    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, true);
                }
                if (void* pending = take_pending()) {
                    m_current_drawable = pending;
                    return pending;
                }
            }
            return nullptr;
        }

        // Off-main Present: INTERVAL_IMMEDIATE must not block in
        // nextDrawable (Learn D3DPRESENT_INTERVAL_IMMEDIATE). Take a
        // pending drawable or skip the frame. INTERVAL_ONE may wait.
        if (!layer.displaySyncEnabled) {
            if (void* pending = take_pending()) {
                m_current_drawable = pending;
                return pending;
            }
            // One acquire at a time, never after the destructor started
            // (start_drawable_acquire).
            start_drawable_acquire();
            return nullptr;
        }

        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) {
            return nullptr;
        }

        m_current_drawable = (__bridge_retained void*)drawable;
        return m_current_drawable;
    }
}

void* MetalSwapchain::next_drawable_blocking() {
    @autoreleasepool {
        if (m_current_drawable) {
            CFRelease(m_current_drawable);
            m_current_drawable = nullptr;
        }
        CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
        if (!layer || pthread_main_np() != 0) {
            return next_drawable();
        }
        void* pending = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_drawable_mu);
            pending = m_pending_drawable;
            m_pending_drawable = nullptr;
        }
        if (pending) {
            m_current_drawable = pending;
            return pending;
        }
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) {
            return nullptr;
        }
        m_current_drawable = (__bridge_retained void*)drawable;
        return m_current_drawable;
    }
}

void MetalSwapchain::request_layer_refit() {
    queue_async_layer_refit();
}

void MetalSwapchain::present(void* cmd_buf, u32 sync_interval) {
    if (!m_current_drawable || !cmd_buf) {
        std::fprintf(stderr, "[swapchain] WARNING: present with null drawable or command buffer\n");
        return;
    }
    void* current = m_current_drawable;
    m_current_drawable = nullptr;
    present_drawable(current, cmd_buf, sync_interval);
    CFRelease(current);
}

void MetalSwapchain::present_drawable(void* drawable_ref, void* cmd_buf,
                                      u32 sync_interval) {
    @autoreleasepool {
        id<MTLCommandBuffer> buffer = (__bridge id<MTLCommandBuffer>)cmd_buf;
        id<CAMetalDrawable> drawable = (__bridge id<CAMetalDrawable>)drawable_ref;

        // Cap presentation by RATE, not by the panel.
        //
        // Vsync means display refresh: a 60 Hz panel is a 60 fps cap, a 240 Hz
        // panel is effectively none. Each present costs a full-screen staging
        // blit plus a submit. A guest whose main thread is also its loader
        // then blocks inside MetalSubmitQueue::submit: sampled on a 240 Hz
        // panel, ~10% of that thread's time is left for loading, against ~78%
        // at 60 presents per second.
        //
        // afterMinimumDuration paces at the API level and still presents every
        // frame. That distinction matters: skipping presents to cap the rate can
        // make a guest flicker or hang its frame loop, because the loop
        // desynchronises when a Present does not land.
        //
        // The DEFAULT follows the display, it is not 60.
        //
        // A fixed 60 would be a ceiling for every program. On a 240 Hz panel that is not
        // just three quarters of the frames thrown away: afterMinimumDuration
        // asks CA to hold the drawable on screen for at least that long, so a
        // frame finished 4 ms after the last one still waits until 16.7 ms.
        // That is ~12 ms of added click-to-photon latency on every frame, on a
        // display fast enough to make it obvious.
        //
        // The cap's real job is to stop an unbounded present rate from
        // starving a guest whose main thread is also its loader; the panel's
        // own refresh is the right bound for that. VITREO_PRESENT_MAX_FPS
        // still overrides, and 0 disables the cap entirely.
        static const double min_duration = [] {
            if (const char* env = switches::graphics_metal::present_max_fps.c_str()) {
                const double fps = std::atof(env);
                return fps > 0.0 ? 1.0 / fps : 0.0;
            }
            const double hz = highest_refresh_rate();
            std::fprintf(stderr,
                         "[swapchain] present pacing: %.0f fps (display)\n", hz);
            return 1.0 / hz;
        }();
        // DXGI SyncInterval n (1..4): the frame stays up for at least n
        // refresh periods (Learn IDXGISwapChain::Present).
        const double interval_duration =
            min_duration * static_cast<double>(std::max<u32>(sync_interval, 1));
        if (m_vsync && interval_duration > 0.0 &&
            [buffer respondsToSelector:@selector(presentDrawable:
                                                 afterMinimumDuration:)]) {
            [buffer presentDrawable:drawable
                afterMinimumDuration:interval_duration];
        } else {
            [buffer presentDrawable:drawable];
        }

        note_frame(static_cast<u32>(drawable.texture.width),
                   static_cast<u32>(drawable.texture.height));

        // Start recycling the NEXT drawable now, while the guest is busy
        // producing frame N+1.
        //
        // next_drawable() is a mailbox that returns null -- dropping the frame --
        // whenever nothing is already pending. If an acquisition started only at
        // that point, the steady state would be present, skip, present, skip: the
        // guest asks, finds nothing, starts an acquire and loses the frame; the
        // drawable then sits ready until the guest comes back a whole frame later.
        // That is exactly half rate: frames paced for 60 fps are shown at 30.
        //
        // Priming here keeps the never-block-the-guest property that motivated
        // the mailbox (nextDrawable waits on the main CFRunLoop to recycle, so
        // blocking in it starves the guest) while removing the dropped frame.
        // maximumDrawableCount is the swapchain's buffer count, so holding one
        // pending plus one current still leaves the pool a spare.
        start_drawable_acquire();
    }
}

void MetalSwapchain::note_frame(u32 width, u32 height) {
    // One frame reached the compositor. See present_rate.hpp: this is the
    // only place an out-of-process swapchain's frame rate is observable.
    vitreo::graphics::note_present(m_vsync);
    vitreo::graphics::note_present_size(width, height);
    // Stops the click-to-pixels clock started when the action was
    // dequeued: this frame is the guest's visible answer to it.
    (void)vitreo::windowing::input_latency::take_pending_action_age();
}

std::shared_ptr<MetalFramePacer> MetalSwapchain::frame_pacer(u32 pixel_format) {
    if (!frame_generation() && m_pacer == nullptr) return nullptr;
    if (!frame_generation() || !m_opaque || !m_standard_colors || m_composition_mode ||
        pixel_format != m_pixel_format || !MetalFramePacer::handles(pixel_format) ||
        placement().active) {
        stop_pacing();
        return nullptr;
    }
    if (m_pacer != nullptr) return m_pacer;
    if (m_next_pacer == nullptr) {
        // The main thread knows the display, and the GPU programs take a while
        // to compile. Frames go on without it.
        auto next = std::make_shared<PacerInTheMaking>();
        m_next_pacer = next;
        CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
        dispatch_async(dispatch_get_main_queue(), ^{
          next->screen = make_layer_screen((__bridge void*)layer, highest_refresh_rate());
          dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            next->pacer = MetalFramePacer::create((__bridge void*)layer.device, pixel_format,
                                                  std::move(next->screen));
            next->done.store(true, std::memory_order_release);
          });
        });
    }
    if (!m_next_pacer->done.load(std::memory_order_acquire) || m_next_pacer->pacer == nullptr) {
        return nullptr;
    }
    {
        // The frames that wait for a drawable are shown first.
        std::lock_guard<std::mutex> lock(m_drawable_mu);
        if (m_closing || !m_blits.empty()) return nullptr;
        m_paced = true;
    }
    if (m_current_drawable != nullptr) CFRelease(std::exchange(m_current_drawable, nullptr));
    const std::shared_ptr<MetalFramePacer> pacer = m_next_pacer->pacer;
    m_next_pacer.reset();
    {
        std::lock_guard<std::mutex> lock(m_pacer_mu);
        if (m_pacer_closed) return nullptr;
        m_pacer = pacer;
    }
    // Behind the last nextDrawable, whose drawable goes back.
    dispatch_async((__bridge dispatch_queue_t)m_acquire_queue, ^{
      void* unused = nullptr;
      {
          std::lock_guard<std::mutex> lock(m_drawable_mu);
          unused = std::exchange(m_pending_drawable, nullptr);
      }
      if (unused != nullptr) CFRelease(unused);
      pacer->start();
    });
    apply_display_sync();
    return pacer;
}

void MetalSwapchain::stop_pacing() {
    m_next_pacer.reset();
    if (m_pacer == nullptr) return;
    m_pacer->stop();
    {
        std::lock_guard<std::mutex> lock(m_pacer_mu);
        m_pacer.reset();
    }
    {
        std::lock_guard<std::mutex> lock(m_drawable_mu);
        m_paced = false;
    }
    apply_display_sync();
}

void MetalSwapchain::apply_display_sync() {
    std::shared_ptr<RefitTarget> target = m_refit_target;
    dispatch_async(dispatch_get_main_queue(), ^{
      std::lock_guard<std::mutex> lock(target->mutex);
      if (MetalSwapchain* self = target->swapchain; self != nullptr && self->m_layer != nullptr) {
          CAMetalLayer* layer = (__bridge CAMetalLayer*)self->m_layer;
          layer.displaySyncEnabled = !self->m_paced && resolve_vsync(self->m_vsync) ? YES : NO;
          self->update_heartbeat_on_main();
      }
    });
}

void MetalSwapchain::update_heartbeat_on_main() {
    // macOS composes the screen when something on it changes. Pictures that
    // are the only change set the pace themselves, and it comes out uneven:
    // some are on the display for a millisecond, others for three refreshes.
    // In full screen nothing is composed, and nothing should make it so.
    CALayer* host = ((__bridge CAMetalLayer*)m_layer).superlayer;
    const bool wanted = m_paced && host != nil && m_direct_display.last_block != DirectDisplayBlock::None;
    if (wanted == (m_heartbeat != nullptr)) return;
    if (!wanted) {
        [(__bridge_transfer CALayer*)std::exchange(m_heartbeat, nullptr) removeFromSuperlayer];
        return;
    }
    if (@available(macOS 14.0, *)) {
        CALayer* beat = [CALayer layer];
        beat.frame = CGRectMake(0, 0, 1, 1);
        beat.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        CABasicAnimation* change = [CABasicAnimation animationWithKeyPath:@"opacity"];
        change.fromValue = @0.01;
        change.toValue = @0.05;
        change.duration = 1.0;
        change.autoreverses = YES;
        change.repeatCount = HUGE_VALF;
        change.removedOnCompletion = NO;
        const double hz = highest_refresh_rate();
        const auto rate = static_cast<float>(hz > 0.0 ? hz : 60.0);
        change.preferredFrameRateRange = CAFrameRateRangeMake(rate, rate, rate);
        [beat addAnimation:change forKey:@"heartbeat"];
        [host insertSublayer:beat below:(__bridge CAMetalLayer*)m_layer];
        m_heartbeat = (__bridge_retained void*)beat;
    }
}

void MetalSwapchain::set_placement(u32 src_width, u32 src_height, i32 x,
                                   i32 y, u32 width, u32 height,
                                   u32 client_width, u32 client_height) {
    if (m_layer == nullptr || src_width == 0 || src_height == 0 ||
        client_width == 0 || client_height == 0) {
        return;
    }
    const Placement next{true, src_width, src_height, x, y, width, height,
                         client_width, client_height};
    Placement previous;
    {
        std::lock_guard<std::mutex> lock(m_placement_mu);
        previous = m_placement;
        m_placement = next;
    }
    if (previous == next) {
        // Unchanged: a host resize still refits asynchronously.
        queue_async_layer_refit();
        return;
    }
    run_on_main_sync(^{
      @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
        if (!layer) return;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (!previous.active || previous.src_width != src_width ||
            previous.src_height != src_height) {
            layer.drawableSize = CGSizeMake(src_width, src_height);
        }
        if (!previous.active && layer.superlayer != nil) {
            // Outside the rectangle the view shows what lies beneath.
            layer.superlayer.backgroundColor =
                CGColorGetConstantColor(kCGColorClear);
            layer.superlayer.opaque = NO;
        }
        [CATransaction commit];
        apply_layer_frame_on_main();
      }
    });
}

void MetalSwapchain::clear_placement() {
    {
        std::lock_guard<std::mutex> lock(m_placement_mu);
        if (!m_placement.active) return;
        m_placement = {};
    }
    m_layer_frame_ready.store(false, std::memory_order_release);
    run_on_main_sync(^{
      @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
        if (!layer) return;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        layer.drawableSize = CGSizeMake(m_width, m_height);
        if (layer.superlayer != nil && layer.opaque) {
            layer.superlayer.backgroundColor =
                CGColorGetConstantColor(kCGColorBlack);
            layer.superlayer.opaque = YES;
        }
        [CATransaction commit];
        apply_layer_frame_on_main();
      }
    });
}

void MetalSwapchain::resize(u32 width, u32 height) {
    m_layer_frame_ready.store(false, std::memory_order_release);
    run_on_main_sync(^{
      @autoreleasepool {
        m_width  = width;
        m_height = height;

        CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
        layer.drawableSize = CGSizeMake(width, height);

        std::fprintf(stderr, "[swapchain] resized to %ux%u\n", width, height);
      }
    });
    update_layer_frame();
}

void MetalSwapchain::set_color_space(u32 space) {
    m_standard_colors = space == 0;
    run_on_main_sync(^{
      @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
        if (!layer) return;
        // BackendColorSpace: 0 sRGB, 1 extended linear sRGB (scRGB),
        // 2 BT.2100 PQ, 3 BT.2020 with the sRGB curve.
        CFStringRef name = kCGColorSpaceSRGB;
        bool extended = false;
        switch (space) {
        case 1:
            name = kCGColorSpaceExtendedLinearSRGB;
            extended = true;
            break;
        case 2:
            name = kCGColorSpaceITUR_2100_PQ;
            extended = true;
            break;
        case 3:
            name = kCGColorSpaceITUR_2020_sRGBGamma;
            break;
        default:
            break;
        }
        CGColorSpaceRef color_space = CGColorSpaceCreateWithName(name);
        layer.colorspace = color_space;
        if (color_space) CGColorSpaceRelease(color_space);
        layer.wantsExtendedDynamicRangeContent = extended ? YES : NO;
      }
    });
}

void MetalSwapchain::set_hdr10_metadata(const std::vector<u8>& hdr10) {
    // DXGI_HDR_METADATA_HDR10 (dxgi1_5.h, little-endian): Red, Green, Blue
    // primaries and WhitePoint as UINT16 x/y in 0.00002 units, then UINT
    // MaxMasteringLuminance (nits) and MinMasteringLuminance (0.0001 nits),
    // then UINT16 MaxContentLightLevel and MaxFrameAverageLightLevel.
    // CAEDRMetadata takes the SEI payloads: the mastering display colour
    // volume (big-endian G, B, R primaries, white point, max and min
    // luminance in 0.0001 cd/m2) and the content light level.
    std::vector<u8> display;
    std::vector<u8> content;
    if (hdr10.size() == 28) {
        const auto u16_at = [&](usize offset) {
            return static_cast<u16>(hdr10[offset] | (hdr10[offset + 1] << 8));
        };
        const auto u32_at = [&](usize offset) {
            return static_cast<u32>(hdr10[offset]) |
                   (static_cast<u32>(hdr10[offset + 1]) << 8) |
                   (static_cast<u32>(hdr10[offset + 2]) << 16) |
                   (static_cast<u32>(hdr10[offset + 3]) << 24);
        };
        const auto put16 = [](std::vector<u8>& out, u16 value) {
            out.push_back(static_cast<u8>(value >> 8));
            out.push_back(static_cast<u8>(value));
        };
        const auto put32 = [](std::vector<u8>& out, u32 value) {
            out.push_back(static_cast<u8>(value >> 24));
            out.push_back(static_cast<u8>(value >> 16));
            out.push_back(static_cast<u8>(value >> 8));
            out.push_back(static_cast<u8>(value));
        };
        // Green, blue, red (SEI order) from red@0, green@4, blue@8.
        for (const usize primary : {usize{4}, usize{8}, usize{0}}) {
            put16(display, u16_at(primary));
            put16(display, u16_at(primary + 2));
        }
        put16(display, u16_at(12));
        put16(display, u16_at(14));
        const u64 max_nits = u32_at(16);
        put32(display, static_cast<u32>(std::min<u64>(max_nits * 10000u,
                                                       0xFFFFFFFFu)));
        put32(display, u32_at(20));
        put16(content, u16_at(24));
        put16(content, u16_at(26));
    }
    run_on_main_sync(^{
      @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
        if (!layer) return;
        if (display.empty()) {
            layer.EDRMetadata = nil;
            return;
        }
        NSData* display_info = [NSData dataWithBytes:display.data()
                                              length:display.size()];
        NSData* content_info = [NSData dataWithBytes:content.data()
                                              length:content.size()];
        layer.EDRMetadata =
            [CAEDRMetadata HDR10MetadataWithDisplayInfo:display_info
                                            contentInfo:content_info
                                     opticalOutputScale:100.0f];
      }
    });
}

void MetalSwapchain::set_background_color(float r, float g, float b,
                                          float a) {
    run_on_main_sync(^{
      @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
        CALayer* host = layer != nil ? layer.superlayer : nil;
        if (!host) return;
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        const CGFloat components[4] = {r, g, b, a};
        CGColorRef color = CGColorCreate(srgb, components);
        host.backgroundColor = color;
        if (color) CGColorRelease(color);
        if (srgb) CGColorSpaceRelease(srgb);
      }
    });
}

void MetalSwapchain::set_vsync(bool enabled) {
    if (m_vsync == enabled) {
        return;
    }
    m_vsync = enabled;
    run_on_main_sync(^{
      @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)m_layer;
        if (layer) layer.displaySyncEnabled = !m_paced && resolve_vsync(enabled) ? YES : NO;
      }
    });
}

} // namespace vitreo::graphics
