// SPDX-License-Identifier: LGPL-2.1-only

/// @file cocoa_event_pump.mm
/// @brief Draining AppKit events into the guest message queue.
///
/// Two functions, one seam. Win32 guests drive their own message loop, calling
/// GetMessage or PeekMessage and expecting to block or poll on *their* queue.
/// AppKit expects the application to run NSApplication's loop and receive
/// events by callback. Neither will yield to the other.
///
/// `pump_events` reconciles them by pulling whatever AppKit has ready,
/// translating it, and posting it to the guest queue without blocking.
/// `wait_events` blocks when the guest asked to wait, while staying responsive
/// enough that the window server does not consider the app hung.
///
/// This must run on the main thread -- AppKit requires it -- which is why the
/// guest's message loop is pinned there and worker threads reach it through
/// the queue rather than calling in directly.
///
/// Split out of cocoa_bridge.mm. Both are declared in cocoa_bridge.hpp.

#include <chrono>
#include <pthread.h>
#include "windowing/cocoa/cocoa_perf_overlay.h"
#import <Cocoa/Cocoa.h>
#import <QuartzCore/CATransaction.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CAShapeLayer.h>
#import <objc/runtime.h>
#include "windowing/cocoa/objc_helpers.h"
#include <functional>
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "windowing/messages/input_latency.hpp"
#include "windowing/windowing_switches.hpp"
#include "core/base/diag_switches.hpp"
#include "core/base/profile_switches.hpp"
#include "windowing/cocoa/app_icon_presentation.hpp"
#include "windowing/model/diag_flags.hpp"
#include "graphics/common/perf_diag.hpp"
#include "graphics/common/surface_presenter.hpp"
#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <algorithm>
#include <CoreFoundation/CFRunLoop.h>
#include <CoreGraphics/CGEventSource.h>
#include <mach/mach_time.h>
#include <atomic>

#include "windowing/cocoa/objc_helpers.h"
#include <functional>
#include "windowing/cocoa/cocoa_bridge.hpp"

namespace vitreo::windowing {

namespace {
// VITREO_LONG_WAITS (see winapi log_long_wait): host-side blocks over the
// threshold, to place a frame hitch.
inline void log_long_host_wait(const char* what,
                               std::chrono::steady_clock::time_point t0) {
    static const long long threshold_ns = [] {
        if (!switches::profile::long_waits.is_present()) return -1LL;
        const long ms = static_cast<long>(switches::profile::long_waits.value_i64());
        return static_cast<long long>(ms > 1 ? ms : 20) * 1000000LL;
    }();
    if (threshold_ns < 0) return;
    const long long ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - t0).count();
    if (ns < threshold_ns) return;
    unsigned long long tid = 0;
    pthread_threadid_np(nullptr, &tid);
    std::fprintf(stderr, "[long-wait] tid=%llu host:%s blocked=%.1fms\n", tid, what,
                 static_cast<double>(ns) / 1e6);
}
}  // namespace

namespace {
// Only the main thread changes depth; signal producers read it to decide
// whether to post a wake event. Nested pumps must leave that event for the
// enclosing nextEventMatchingMask read.
std::atomic<unsigned> native_event_wait_depth{0};
struct NativeEventWaitScope {
    NativeEventWaitScope() { ++native_event_wait_depth; }
    ~NativeEventWaitScope() { --native_event_wait_depth; }
};
// Main-thread only. Translating an event can synchronously query a guest
// wndproc, whose wait services queued native work. A second pump must not
// dequeue the following input before this event has reached its guest queue.
// Learn, About Messages and Message Queues: system input is routed one at a
// time and appended in FIFO order. Keep native-work servicing reentrant;
// serialize only AppKit dequeue/dispatch/translation across both drain paths.
unsigned native_event_dispatch_depth = 0;
struct NativeEventDispatchScope {
    const bool acquired = native_event_dispatch_depth == 0;
    NativeEventDispatchScope() { if (acquired) ++native_event_dispatch_depth; }
    ~NativeEventDispatchScope() { if (acquired) --native_event_dispatch_depth; }
};
} // namespace

bool vtr_main_event_wait_active() noexcept {
    return native_event_wait_depth.load(std::memory_order_seq_cst) != 0;
}

void CocoaBridge::post_client_mouse_message(MessageQueue& queue, HWND target,
                                             u32 mouse_message, u64 w_param,
                                             u64 l_param) {
    // MA_ACTIVATEANDEAT / MA_NOACTIVATEANDEAT: the click's button-down is
    // discarded (Learn WM_MOUSEACTIVATE); its button-up is still delivered.
    if (mouse_message == WM::LBUTTONDOWN || mouse_message == WM::LBUTTONDBLCLK ||
        mouse_message == WM::RBUTTONDOWN || mouse_message == WM::RBUTTONDBLCLK ||
        mouse_message == WM::MBUTTONDOWN) {
        HWND eat = target;
        if (m_mouse_activate_eat_hwnd.compare_exchange_strong(eat, NULL_HWND,
                                                              std::memory_order_acq_rel)) {
            return;
        }
    }
    i32 client_x = static_cast<i16>(l_param & 0xFFFFu);
    i32 client_y = static_cast<i16>((l_param >> 16) & 0xFFFFu);
    // Capture the event's screen point before translating its client point
    // into a child HWND. GetMessagePos must not sample a later cursor move.
    Point screen_point{client_x, client_y};
    const auto source = m_windows.find(target);
    if (source != m_windows.end() && source->second.ns_window) {
        NSWindow* window = reinterpret_cast<NSWindow*>(source->second.ns_window);
        NSView* content = [window contentView];
        const NSPoint content_point = NSMakePoint(client_x, client_y);
        const NSPoint window_point = [content convertPoint:content_point toView:nil];
        const NSPoint fallback = vtr_win32_point_in_view(content, content_point);
        screen_point = {static_cast<i32>(fallback.x), static_cast<i32>(fallback.y)};
        (void)map_native_point_to_guest_surface(window, window_point,
            source->second.fullscreen, screen_point.x, screen_point.y);
        const Point origin = guest_client_origin(target);
        screen_point.x += origin.x;
        screen_point.y += origin.y;
    }
    // Mouse capture. Learn (SetCapture): "the window receives all mouse input
    // until the application calls ReleaseCapture", regardless of which window
    // the pointer is actually over, and lParam is in the CAPTURE window's
    // client coordinates. Routing by pointer position instead left a
    // a guest waiting on a captured window for events that
    // kept going somewhere else: it shows a tooltip, takes capture, and from
    // then on the app painted normally but no longer scrolled or responded
    // to clicks.
    const HWND capture = m_mouse_capture_hwnd.load(std::memory_order_acquire);
    HWND containing_hwnd = target;
    if (capture != NULL_HWND) {
        const auto capture_it = m_windows.find(capture);
        if (capture_it != m_windows.end()) {
            const Point origin = guest_client_origin(capture);
            client_x = screen_point.x - origin.x;
            client_y = screen_point.y - origin.y;
        } else if (source != m_windows.end() && source->second.ns_window) {
            // A child HWND holds the capture (a list box captures on
            // WM_LBUTTONDOWN): lParam is in ITS client coordinates, so map
            // the content point through its client view -- the guest-painted
            // surface when it has one, else its control view.
            NSView* child_view = nil;
            const auto pixel_it = m_guest_pixel_views.find(capture);
            if (pixel_it != m_guest_pixel_views.end() && pixel_it->second != nullptr) {
                child_view = (__bridge NSView*)pixel_it->second;
            } else if (const auto ctrl_it = m_controls.find(capture);
                       ctrl_it != m_controls.end() && ctrl_it->second != nullptr) {
                child_view = (__bridge NSView*)ctrl_it->second;
            }
            NSWindow* window = reinterpret_cast<NSWindow*>(source->second.ns_window);
            if (child_view != nil && [child_view window] == window) {
                NSView* content = [window contentView];
                const NSPoint child_point = vtr_win32_point_in_view(
                    child_view, [child_view convertPoint:NSMakePoint(client_x, client_y)
                                                fromView:content]);
                client_x = static_cast<i32>(std::floor(child_point.x));
                client_y = static_cast<i32>(std::floor(child_point.y));
            }
        }
        target = capture;
        containing_hwnd = capture;
    } else {
        target = retarget_presentation_mouse(target, client_x, client_y,
                                             &containing_hwnd);
    }
    l_param = (static_cast<u64>(static_cast<u16>(client_y)) << 16) |
              static_cast<u16>(client_x);

    // VITREO_MOUSE_DIAG: one short line per mouse message. Deliberately far
    // cheaper than VITREO_TRACE, which slows the guest enough to hide the
    // tooltip input stall entirely.
    // VITREO_MOUSE_DIAG=<path>: one short line per mouse message into a
    // BUFFERED file. VITREO_TRACE writes unbuffered stderr for every API call,
    // which slows the guest enough to hide this stall completely, so the probe
    // that looks for it must not do that.
    static std::FILE* const mouse_diag = [] () -> std::FILE* {
        const char* path = switches::diag::mouse_diag.c_str();
        if (path == nullptr || *path == '\0') return nullptr;
        std::FILE* f = std::fopen(path, "w");
        if (f != nullptr) std::atexit([] { });
        return f;
    }();
    if (mouse_diag != nullptr) {
        std::fprintf(mouse_diag, "msg=%x hwnd=%x cap=%x pt=%d,%d\n",
                     mouse_message, target,
                     m_mouse_capture_hwnd.load(std::memory_order_relaxed),
                     client_x, client_y);
    }

    MSG mouse{};
    mouse.hwnd = target;
    mouse.message = mouse_message;
    mouse.wParam = w_param;
    mouse.lParam = l_param;
    mouse.time = static_cast<u32>(continuous_tick_count_ms());
    mouse.pt = screen_point;
    // Learn WM_SETCURSOR: sent only while the mouse is not captured. A hosted
    // peer child has no wndproc in this process, so its input goes to the
    // nearest local parent, but WM_SETCURSOR's wParam still names the peer.
    if (capture == NULL_HWND) mouse.cursor_hwnd = containing_hwnd;
    queue.post_input(mouse);
}

void CocoaBridge::post_button_mouse_message(HWND button, u32 mouse_message, u64 w_param,
                                            void* ns_view, double window_x, double window_y) {
    NSView* view = (__bridge NSView*)ns_view;
    NSWindow* window = [view window];
    if (view == nil || window == nil || m_queue == nullptr) return;
    const NSPoint window_point = NSMakePoint(window_x, window_y);
    // lParam: the button's client coordinates (its view is its client area).
    const NSPoint local = vtr_win32_point_in_view(view, [view convertPoint:window_point fromView:nil]);
    const i32 client_x = static_cast<i32>(std::floor(local.x));
    const i32 client_y = static_cast<i32>(std::floor(local.y));
    // MSG.pt: the guest screen point, as post_client_mouse_message derives
    // it for the top-level window.
    Point screen_point{client_x, client_y};
    const HWND top = find_hwnd_for_window((__bridge void*)window);
    const auto source = m_windows.find(top);
    if (source != m_windows.end()) {
        i32 top_x = 0, top_y = 0;
        if (map_native_mouse_point(window, window_point, top_x, top_y, source->second.fullscreen)) {
            NSView* content = [window contentView];
            const NSPoint content_point = NSMakePoint(top_x, top_y);
            const NSPoint fallback = vtr_win32_point_in_view(content, content_point);
            screen_point = {static_cast<i32>(fallback.x), static_cast<i32>(fallback.y)};
            (void)map_native_point_to_guest_surface(window, [content convertPoint:content_point toView:nil],
                source->second.fullscreen, screen_point.x, screen_point.y);
            const Point origin = guest_client_origin(top);
            screen_point.x += origin.x;
            screen_point.y += origin.y;
        }
    }
    if (mouse_message == WM::LBUTTONDOWN || mouse_message == WM::LBUTTONDBLCLK) {
        note_native_mouse_button_transition(0x01, true, button);
    } else if (mouse_message == WM::LBUTTONUP) {
        note_native_mouse_button_transition(0x01, false, button);
    }
    MSG mouse{};
    mouse.hwnd = button;
    mouse.message = mouse_message;
    mouse.wParam = w_param;
    mouse.lParam = (static_cast<u64>(static_cast<u16>(client_y)) << 16) | static_cast<u16>(client_x);
    mouse.time = static_cast<u32>(continuous_tick_count_ms());
    mouse.pt = screen_point;
    // cursor_hwnd unset: delivered as captured input, with no hit test.
    m_queue->post_input(mouse);
}

HWND CocoaBridge::retarget_presentation_mouse(HWND target, i32& client_x,
                                               i32& client_y,
                                               HWND* containing_hwnd) const {
    if (containing_hwnd != nullptr) {
        *containing_hwnd = target;
    }
    const auto window_it = m_windows.find(target);
    if (window_it == m_windows.end() || window_it->second.ns_window == nullptr) {
        return target;
    }

    NSWindow* window =
        reinterpret_cast<NSWindow*>(window_it->second.ns_window);
    // Host events are view points. Map through the presented surface here
    // in every mode -- including exclusive, where a 1920×1200 backbuffer is
    // aspect-fitted into an 1800×1169 point view.
    const bool apply_drawable_map = retarget_applies_presentation_drawable_map(
        window_it->second.fullscreen);
    const bool clamp_letterbox = window_it->second.fullscreen;
    NSView* content = [window contentView];
    const NSPoint content_point = NSMakePoint(client_x, client_y);
    // AppKit hitTest takes the receiver's SUPERview coordinates.
    NSView* view = [content hitTest:[content convertPoint:content_point toView:content.superview]];
    if (diag::input_diag()) {
        static unsigned presentation_hit_logs = 0;
        if (presentation_hit_logs++ < 8) {
            std::fprintf(stderr,
                         "[input] presentation hit target=0x%x point=(%d,%d) "
                         "view=%s presentations=%zu\n",
                         target, client_x, client_y,
                         view != nil
                             ? [NSStringFromClass([view class]) UTF8String]
                             : "nil",
                         m_presentation_views.size());
            for (const auto& [child, native_view] : m_presentation_views) {
                if (native_view == nullptr) continue;
                NSView* presentation = (__bridge NSView*)native_view;
                const NSPoint local = [presentation
                    convertPoint:content_point
                     fromView:content];
                const NSRect bounds = [presentation bounds];
                std::fprintf(stderr,
                             "[input] presentation child=0x%x class=%s "
                             "local=(%.1f,%.1f) bounds=(%.1f,%.1f %.1fx%.1f) "
                             "inside=%d hidden=%d same-window=%d\n",
                             child,
                             [NSStringFromClass([presentation class]) UTF8String],
                             local.x, local.y, bounds.origin.x, bounds.origin.y,
                             bounds.size.width, bounds.size.height,
                             NSPointInRect(local, bounds) ? 1 : 0,
                             [presentation isHiddenOrHasHiddenAncestor] ? 1 : 0,
                             [presentation window] == window ? 1 : 0);
            }
        }
    }
    HWND transport_hit = NULL_HWND;
    while (view != nil && view != content) {
        // A hidden transport subview leaves its visible peer container in
        // the hit path. Keep that containing HWND while routing input to
        // the nearest local procedure on an ancestor.
        for (const HWND child : m_hosted_peer_children) {
            const auto peer = m_controls.find(child);
            if (peer != m_controls.end() && peer->second != nullptr &&
                (__bridge NSView*)peer->second == view && transport_hit == NULL_HWND)
                transport_hit = child;
        }
        // SysLink is drawn natively but its input belongs to the HWND's
        // class procedure (LM_HITTEST / NM_CLICK), like a pixel view.
        if ([view isKindOfClass:[VtrPixelView class]] ||
            [view isKindOfClass:[VtrSysLinkView class]]) {
            for (const auto& [child, native_view] : m_controls) {
                if (native_view != nullptr &&
                    (__bridge NSView*)native_view == view) {
                    if (containing_hwnd != nullptr) *containing_hwnd = transport_hit != NULL_HWND ? transport_hit : child;
                    const NSPoint child_point = vtr_win32_point_in_view(
                        view, [view convertPoint:content_point fromView:content]);
                    client_x = static_cast<i32>(child_point.x);
                    client_y = static_cast<i32>(child_point.y);
                    return child;
                }
            }
        }
        for (const auto& [child, native_view] : m_guest_pixel_views) {
            if (native_view != nullptr &&
                (__bridge NSView*)native_view == view) {
                if (containing_hwnd != nullptr) *containing_hwnd = transport_hit != NULL_HWND ? transport_hit : child;
                const NSPoint child_point = vtr_win32_point_in_view(
                    view, [view convertPoint:content_point fromView:content]);
                client_x = static_cast<i32>(child_point.x);
                client_y = static_cast<i32>(child_point.y);
                return child;
            }
        }
        for (const auto& [child, native_view] : m_presentation_views) {
            if (native_view != nullptr &&
                (__bridge NSView*)native_view == view) {
                if (containing_hwnd != nullptr) *containing_hwnd = child;
                // Cross-process peer hosts are NSViews only -- there is no local
                // WindowData/wndproc. Retargeting posts WM_* to that HWND and
                // MessageLoopManager drops them ("hwnd not found"), so clicks
                // appear to do nothing. Route to the nearest local ancestor
                // HWND. A peer compositor is commonly nested under a browser
                // child, so merely keeping the original top-level HWND sends
                // WM_SETCURSOR/WM_MOUSEMOVE to the wrong window and can leave
                // the cursor hidden.
                if (m_hosted_peer_children.find(child) !=
                    m_hosted_peer_children.end()) {
                    for (NSView* ancestor = [view superview];
                         ancestor != nil && ancestor != content;
                         ancestor = [ancestor superview]) {
                        for (const auto& [owner, owner_view] : m_controls) {
                            if (owner_view == nullptr ||
                                (__bridge NSView*)owner_view != ancestor ||
                                m_hosted_peer_children.find(owner) !=
                                    m_hosted_peer_children.end()) {
                                continue;
                            }
                            const NSPoint owner_point =
                                vtr_win32_point_in_view(
                                    ancestor,
                                    [ancestor convertPoint:content_point
                                                   fromView:content]);
                            client_x = static_cast<i32>(owner_point.x);
                            client_y = static_cast<i32>(owner_point.y);
                            if (diag::input_diag()) {
                                std::fprintf(
                                    stderr,
                                    "[input] peer present retarget child=0x%x "
                                    "owner=0x%x\n",
                                    child, owner);
                            }
                            return owner;
                        }
                    }
                    if (diag::input_diag()) {
                        std::fprintf(stderr,
                                     "[input] skip peer present retarget "
                                     "child=0x%x keep=0x%x\n",
                                     child, target);
                    }
                    return target;
                }
                const NSPoint child_point =
                    [view convertPoint:content_point fromView:content];
                // The presentation view can be larger than its drawable:
                // the CAMetalLayer is aspect-fitted inside the view. Win32
                // client coordinates address the drawable, so pointer
                // input must pass through the same viewport transform as
                // the rendered pixels rather than using raw view-local
                // coordinates (which include any letterbox inset).
                //
                if (!apply_drawable_map) {
                    return child;
                }
                if ([view isKindOfClass:[VtrMetalView class]] && view.layer) {
                    for (CALayer* sublayer in view.layer.sublayers) {
                        if (![sublayer isKindOfClass:[CAMetalLayer class]]) {
                            continue;
                        }
                        CAMetalLayer* metal_layer =
                            static_cast<CAMetalLayer*>(sublayer);
                        const CGSize drawable = metal_layer.drawableSize;
                        const NSRect bounds = [view bounds];
                        const graphics::PresentationRect fitted =
                            graphics::aspect_fit_rect(
                                drawable.width, drawable.height,
                                bounds.size.width, bounds.size.height);
                        Point mapped{};
                        if (!map_presentation_point(
                                child_point.x, child_point.y,
                                fitted.x, fitted.y,
                                fitted.width, fitted.height,
                                static_cast<u32>(drawable.width),
                                static_cast<u32>(drawable.height), mapped,
                                clamp_letterbox)) {
                            // A letterbox bar is not part of the child
                            // surface. Leave it targeted at the containing
                            // top-level window in its original coordinates.
                            return target;
                        }
                        client_x = mapped.x;
                        client_y = mapped.y;
                        return child;
                    }
                }
                // Tests, early attachment, and non-Metal presentation
                // views have no drawable transform to apply.
                client_x = static_cast<i32>(child_point.x);
                client_y = static_cast<i32>(child_point.y);
                return child;
            }
        }
        view = [view superview];
    }

    // A cross-process child can be composited beneath a local framebuffer
    // plate. AppKit then hit-tests the plate even though Windows still regards
    // the foreign child HWND as the window containing the pointer. Preserve
    // local dispatch, but recover WM_SETCURSOR.wParam from the hosted peer's
    // view geometry. This is also required while the peer's transport-only
    // presentation subview is hidden after an out-of-process swap-chain
    // handoff; the peer container remains the Windows child surface.
    HWND peer_hit = NULL_HWND;
    NSView* peer_hit_view = nil;
    int peer_hit_depth = -1;
    for (const HWND child : m_hosted_peer_children) {
        const auto control = m_controls.find(child);
        if (control == m_controls.end() || control->second == nullptr) {
            continue;
        }
        NSView* candidate = (__bridge NSView*)control->second;
        if ([candidate window] != window ||
            [candidate isHiddenOrHasHiddenAncestor]) {
            continue;
        }
        const NSPoint local = [candidate convertPoint:content_point
                                             fromView:content];
        if (!NSPointInRect(local, [candidate bounds])) {
            continue;
        }

        int depth = 0;
        for (NSView* ancestor = candidate; ancestor != nil;
             ancestor = [ancestor superview]) {
            ++depth;
        }
        bool prefer = peer_hit_view == nil || depth > peer_hit_depth;
        if (!prefer && depth == peer_hit_depth &&
            [candidate superview] == [peer_hit_view superview]) {
            NSArray<NSView*>* siblings = [[candidate superview] subviews];
            const NSUInteger candidate_index =
                [siblings indexOfObjectIdenticalTo:candidate];
            const NSUInteger current_index =
                [siblings indexOfObjectIdenticalTo:peer_hit_view];
            prefer = candidate_index != NSNotFound &&
                     current_index != NSNotFound &&
                     candidate_index > current_index;
        }
        if (prefer) {
            peer_hit = child;
            peer_hit_view = candidate;
            peer_hit_depth = depth;
        }
    }

    if (peer_hit_view != nil) {
        if (containing_hwnd != nullptr) {
            *containing_hwnd = peer_hit;
        }
        for (NSView* ancestor = [peer_hit_view superview];
             ancestor != nil && ancestor != content;
             ancestor = [ancestor superview]) {
            for (const auto& [owner, owner_view] : m_controls) {
                if (owner_view == nullptr ||
                    (__bridge NSView*)owner_view != ancestor ||
                    m_hosted_peer_children.find(owner) !=
                        m_hosted_peer_children.end()) {
                    continue;
                }
                const NSPoint owner_point = vtr_win32_point_in_view(
                    ancestor,
                    [ancestor convertPoint:content_point fromView:content]);
                client_x = static_cast<i32>(owner_point.x);
                client_y = static_cast<i32>(owner_point.y);
                if (diag::input_diag()) {
                    std::fprintf(stderr,
                                 "[input] peer geometry retarget child=0x%x "
                                 "owner=0x%x\n",
                                 peer_hit, owner);
                }
                return owner;
            }
        }
    }
    return target;
}



// =============================================================================
// Event Pump
// =============================================================================

namespace {
std::atomic<bool> g_main_runloop_drain_active{false};
} // namespace

bool CocoaBridge::main_runloop_drain_active() noexcept {
    return g_main_runloop_drain_active.load(std::memory_order_acquire);
}

void CocoaBridge::install_main_runloop_drain() {
    // VITREO_MAIN_DRAIN_OFF is the off switch for the main-run-loop drain: with
    // it set, MessageLoopManager keeps its poll-pump path (an A/B arm for input
    // delivery latency). pump_events calls this on every pump, so read it once.
    const bool drain_off = switches::windowing::main_drain_off.enabled();
    if (drain_off) return;
    if (![NSThread isMainThread]) return;
    static CFRunLoopObserverRef observer = nullptr;
    if (observer != nullptr) return;

    // BeforeWaiting: AppKit has delivered whatever arrived and the loop is
    // about to sleep. Draining here turns input delivery from "whenever the
    // guest next polls" into "as soon as macOS has it".
    observer = CFRunLoopObserverCreateWithHandler(
        kCFAllocatorDefault, kCFRunLoopBeforeWaiting, /*repeats=*/true,
        /*order=*/0,
        ^(CFRunLoopObserverRef, CFRunLoopActivity) {
            MessageQueue* queue = m_queue;
            if (queue == nullptr) return;
            // pump_events runs its body inline when already on the main
            // thread, and re-entering it from inside its own drain would
            // recurse through sendEvent. One flag, main thread only.
            if (native_event_dispatch_depth != 0 || native_event_wait_depth != 0) return;
            pump_events(*queue);
        });
    if (observer != nullptr) {
        CFRunLoopAddObserver(CFRunLoopGetMain(), observer,
                             kCFRunLoopCommonModes);
        g_main_runloop_drain_active.store(true, std::memory_order_release);
    }
}

namespace {
// How stale is this event? AppKit timestamps it on arrival and
// CACurrentMediaTime shares that base, so this is exactly the
// latency added before the guest can even be told. It is the
// half of input latency the queue probe structurally cannot
// see, and the half a pump interval lands in.
[[gnu::always_inline]] inline void pump_note_event_age(NSEvent* event) {
    switch ([event type]) {
        case NSEventTypeLeftMouseDown:
        case NSEventTypeLeftMouseUp:
        case NSEventTypeRightMouseDown:
        case NSEventTypeRightMouseUp:
        case NSEventTypeMouseMoved:
        case NSEventTypeLeftMouseDragged:
        case NSEventTypeScrollWheel:
        case NSEventTypeKeyDown:
        case NSEventTypeKeyUp: {
            const double age =
                CACurrentMediaTime() - [event timestamp];
            if (age > 0.0 && age < 5.0) {
                input_latency::note_event_age(
                    static_cast<u64>(age * 1e9));
            }
            // A move is not an action the UI owes a frame to; a
            // click, wheel or key is. Only those start the
            // click-to-pixels clock.
            switch ([event type]) {
                case NSEventTypeMouseMoved:
                case NSEventTypeLeftMouseDragged:
                    break;
                default:
                    input_latency::note_action_event();
                    break;
            }
            break;
        }
        default: break;
    }
}
} // namespace

void CocoaBridge::pump_dump_control_frames() {
    static int s_dbg = 0;
    if (++s_dbg == 20) {
        for (auto it = m_controls.begin(); it != m_controls.end(); ++it) {
            NSView* v = (__bridge NSView*)it->second;
            if (![v isKindOfClass:[NSButton class]]) continue;
            NSRect fr = [v frame];
            fprintf(stderr, "[post] hwnd=0x%x frame=(%.0f,%.0f,%.0f,%.0f) '%s'\n",
                    (unsigned)it->first, fr.origin.x, fr.origin.y, fr.size.width, fr.size.height,
                    [[(NSButton*)v title] UTF8String]);
        }
    }
}

void CocoaBridge::pump_bind_queue(MessageQueue& queue) {
    // Only re-patch delegate/handler queue pointers when the queue
    // identity actually changes. A launcher spins on PeekMessage,
    // and iterating every window/button/menu handler on each pump is
    // pure overhead when the queue pointer is unchanged.
    const bool queue_changed = (m_queue != &queue);
    m_queue = &queue;
    // m_queue is now known, so the run-loop observer has something to
    // drain into. Idempotent.
    install_main_runloop_drain();

    if (queue_changed) {
        pump_patch_queue_handlers(queue);
    }
}

void CocoaBridge::pump_patch_queue_handlers(MessageQueue& queue) {
    // Update all window delegates and button handlers with the current
    // queue pointer so that delegate callbacks (windowDidResize, etc.)
    // can post messages directly into the guest message queue.
    for (auto& [hwnd, state] : m_windows) {
        if (state.ns_delegate) {
            VtrWindowDelegate* del = reinterpret_cast<VtrWindowDelegate*>(state.ns_delegate);
            del.queue = &queue;
        }
        for (void* handler_ptr : state.button_handlers) {
            VtrButtonHandler* handler = (__bridge VtrButtonHandler*)handler_ptr;
            handler.queue = &queue;
        }
    }

    // Update menu item handlers with the current queue pointer.
    // Menu handlers are installed before the message loop starts (when
    // m_queue is still null), so they need patching on first connect.
    if (NSMutableArray* handlers = vtr_menu_handlers()) {
        for (VtrMenuItemHandler* handler in handlers) {
            handler.queue = &queue;
        }
    }
}

namespace {

/// Diagnostic key injection for unattended runs. Writing macOS virtual key
/// codes (decimal, whitespace separated) to /tmp/vitreo-key-inject.<pid>
/// makes that process post each as a key-down then key-up NSEvent to its
/// own front window, then delete the file. The events enter the same
/// nextEvent / sendEvent / translate path a keystroke does; posting to the
/// process's own queue needs no Accessibility permission. A token
/// `activate` first brings the process to the front (a guest may ignore
/// keys while inactive); `click:FX,FY` posts a left click at that fraction
/// of the content area (the host cursor is moved there first), `rclick:FX,FY`
/// a right click; `move:DX,DY` posts relative mouse motion (device
/// deltas, for a guest that moves its own cursor); `snapshot` writes each
/// visible window to /tmp/vitreo-snapshot.<pid>.<window>.png (works with
/// the screen locked); `dumpviews` logs the view tree; a key code may carry
/// `ctrl+` / `cmd+` / `shift+` / `alt+` prefixes; `hold:CODE,MS` keeps a key
/// down for MS milliseconds (a guest that polls key state once a frame
/// misses a press and release delivered together); `type:TEXT` types TEXT
/// ('~' = space). Modal panels and menu tracking read the file through
/// vtr_install_key_inject_modal_timer. App-agnostic: nothing
/// names a guest.
void post_injected_keys() {
    static double next_check = 0.0;
    const double now = CACurrentMediaTime();
    if (now < next_check) return;
    next_check = now + 0.25;
    char path[64];
    std::snprintf(path, sizeof(path), "/tmp/vitreo-key-inject.%d",
                  static_cast<int>(::getpid()));
    FILE* file = std::fopen(path, "r");
    if (file == nullptr) return;
    std::vector<std::string> tokens;
    char word[512];
    while (std::fscanf(file, "%511s", word) == 1) tokens.emplace_back(word);
    std::fclose(file);
    std::remove(path);
    // A running modal panel (MessageBox's NSAlert) takes the input, as a
    // user's click would reach it: the app may be inactive with no key window.
    NSWindow* target = [NSApp modalWindow] ?: [NSApp keyWindow] ?: [NSApp mainWindow];
    // A disabled window (EnableWindow FALSE: it ignores the mouse) takes no
    // input; aim at the frontmost enabled window instead, as a click on a
    // disabled owner reaches its modal dialog (an inactive app may have no
    // key or main window at all).
    if (target == nil || [target ignoresMouseEvents]) {
        for (NSWindow* window in [NSApp orderedWindows]) {
            if ([window isVisible] && ![window ignoresMouseEvents]) {
                target = window;
                break;
            }
        }
    }
    if (target == nil) {
        double area = 0.0;
        for (NSWindow* window in [NSApp windows]) {
            if (![window isVisible]) continue;
            const NSRect frame = [window frame];
            if (frame.size.width * frame.size.height > area) {
                area = frame.size.width * frame.size.height;
                target = window;
            }
        }
    }
    for (const std::string& token : tokens) {
        if (token == "dumpviews" && target != nil) {
            // dumpviews - the key window's view tree (class, frame, hidden),
            // for presentation bugs.
            std::function<void(NSView*, int)> dump = [&](NSView* v, int depth) {
                const NSRect f = [v frame];
                std::fprintf(stderr, "[vitreo] view %*s%s frame=(%.0f,%.0f %.0fx%.0f) hidden=%d alpha=%.2f\n",
                             depth * 2, "", [NSStringFromClass([v class]) UTF8String],
                             f.origin.x, f.origin.y, f.size.width, f.size.height, [v isHidden] ? 1 : 0,
                             [v alphaValue]);
                for (NSView* sub in [v subviews]) dump(sub, depth + 1);
            };
            dump([target contentView], 0);
            continue;
        }
        if (token == "snapshot") {
            // snapshot - every visible window's layer tree rendered to
            // /tmp/vitreo-snapshot.<pid>.<window number>.png. Renders the
            // layers directly, so it works while the screen is locked
            // (window-server captures fail then).
            for (NSWindow* window in [NSApp windows]) {
                if (![window isVisible]) continue;
                NSView* root = [[window contentView] superview] ?: [window contentView];
                CALayer* layer = [root layer];
                if (layer == nil) continue;
                const CGFloat scale = [window backingScaleFactor];
                const NSSize size = [root bounds].size;
                const size_t w = static_cast<size_t>(size.width * scale);
                const size_t h = static_cast<size_t>(size.height * scale);
                if (w == 0 || h == 0) continue;
                CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                CGContextRef ctx = CGBitmapContextCreate(nullptr, w, h, 8, 0, space,
                                                         kCGImageAlphaPremultipliedLast);
                CGColorSpaceRelease(space);
                if (ctx == nullptr) continue;
                CGContextScaleCTM(ctx, scale, scale);
                [layer renderInContext:ctx];
                CGImageRef image = CGBitmapContextCreateImage(ctx);
                CGContextRelease(ctx);
                if (image == nullptr) continue;
                NSBitmapImageRep* rep = [[NSBitmapImageRep alloc] initWithCGImage:image];
                CGImageRelease(image);
                NSData* png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                char out[96];
                std::snprintf(out, sizeof(out), "/tmp/vitreo-snapshot.%d.%ld.png",
                              static_cast<int>(::getpid()), static_cast<long>([window windowNumber]));
                [png writeToFile:[NSString stringWithUTF8String:out] atomically:YES];
                std::fprintf(stderr, "[vitreo] snapshot %s title='%s'\n", out,
                             [[window title] UTF8String] ?: "");
            }
            continue;
        }
        if (token.rfind("type:", 0) == 0 && target != nil) {
            // type:TEXT - TEXT as one key-down/key-up pair per character
            // (no key code), for a native text field such as a file
            // panel's. '~' stands for a space, which cannot be a token.
            for (char c : token.substr(5)) {
                if (c == '~') c = ' ';
                NSString* ch = [NSString stringWithFormat:@"%c", c];
                for (const NSEventType type : {NSEventTypeKeyDown, NSEventTypeKeyUp}) {
                    NSEvent* event = [NSEvent keyEventWithType:type
                                                      location:NSZeroPoint
                                                 modifierFlags:0
                                                     timestamp:[[NSProcessInfo processInfo] systemUptime]
                                                  windowNumber:[target windowNumber]
                                                       context:nil
                                                    characters:ch
                                   charactersIgnoringModifiers:ch
                                                     isARepeat:NO
                                                       keyCode:0];
                    if (event != nil) [NSApp postEvent:event atStart:NO];
                }
            }
            std::fprintf(stderr, "[vitreo] key-inject: typed %zu chars to window %ld\n",
                         token.size() - 5, static_cast<long>([target windowNumber]));
            continue;
        }
        if (token == "activate") {
            [NSApp activateIgnoringOtherApps:YES];
            if (target != nil) [target makeKeyAndOrderFront:nil];
            continue;
        }
        if (token.rfind("hold:", 0) == 0 && target != nil) {
            // hold:CODE,MS - key CODE down now, up MS milliseconds later.
            int code = 0;
            int hold_ms = 0;
            if (std::sscanf(token.c_str() + 5, "%d,%d", &code, &hold_ms) != 2 || code < 0 ||
                code > 0x7F || hold_ms < 0) {
                continue;
            }
            const NSInteger number = [target windowNumber];
            NSString* chars = code == 36 ? @"\r" : code == 49 ? @" " : code == 53 ? @"\x1b" : @"";
            const auto post = [number, chars, code](NSEventType type) {
                NSEvent* event = [NSEvent keyEventWithType:type
                                                  location:NSZeroPoint
                                             modifierFlags:0
                                                 timestamp:[[NSProcessInfo processInfo] systemUptime]
                                              windowNumber:number
                                                   context:nil
                                                characters:chars
                               charactersIgnoringModifiers:chars
                                                 isARepeat:NO
                                                   keyCode:static_cast<unsigned short>(code)];
                if (event != nil) [NSApp postEvent:event atStart:NO];
            };
            post(NSEventTypeKeyDown);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(hold_ms) * NSEC_PER_MSEC),
                           dispatch_get_main_queue(), ^{ post(NSEventTypeKeyUp); });
            std::fprintf(stderr, "[vitreo] key-inject: hold %d for %d ms to window %ld\n", code, hold_ms,
                         static_cast<long>(number));
            continue;
        }
        if (token.rfind("move:", 0) == 0 && target != nil) {
            // move:DX,DY - relative mouse motion (device deltas, as a
            // mouse reports them), sent in steps of at most 20.
            double dx = 0.0;
            double dy = 0.0;
            if (std::sscanf(token.c_str() + 5, "%lf,%lf", &dx, &dy) != 2) continue;
            const NSRect frame = [target frame];
            const CGPoint at = CGPointMake(NSMidX(frame),
                                           NSMaxY([[NSScreen screens][0] frame]) - NSMidY(frame));
            const int steps = std::max(1, static_cast<int>(std::ceil(std::max(std::fabs(dx), std::fabs(dy)) / 20.0)));
            for (int i = 0; i < steps; ++i) {
                CGEventRef cg = CGEventCreateMouseEvent(nullptr, kCGEventMouseMoved, at,
                                                        kCGMouseButtonLeft);
                if (cg == nullptr) continue;
                CGEventSetIntegerValueField(cg, kCGMouseEventDeltaX,
                                            static_cast<int64_t>(std::lround(dx / steps)));
                CGEventSetIntegerValueField(cg, kCGMouseEventDeltaY,
                                            static_cast<int64_t>(std::lround(dy / steps)));
                CGEventSetIntegerValueField(cg, kCGMouseEventWindowUnderMousePointer,
                                            [target windowNumber]);
                CGEventSetIntegerValueField(cg, kCGMouseEventWindowUnderMousePointerThatCanHandleThisEvent,
                                            [target windowNumber]);
                NSEvent* event = [NSEvent eventWithCGEvent:cg];
                CFRelease(cg);
                if (event != nil) [NSApp postEvent:event atStart:NO];
            }
            std::fprintf(stderr, "[vitreo] key-inject: move %.0f,%.0f in %d steps\n", dx, dy, steps);
            continue;
        }
        // click@WINDOW:FX,FY / drag@WINDOW:... - the same aimed at the window
        // with that number (as snapshot names it), e.g. a popup menu.
        std::string spec = token;
        // shift+click... - the click with Shift held (flagsChanged around it,
        // the mouse events carrying the flag), e.g. a straight-line stroke.
        NSEventModifierFlags click_flags = 0;
        if (spec.rfind("shift+click", 0) == 0) {
            click_flags = NSEventModifierFlagShift;
            spec = spec.substr(6);
        }
        NSWindow* aimed = target;
        if (const usize at_sign = spec.find('@'); at_sign != std::string::npos &&
            (spec.rfind("click@", 0) == 0 || spec.rfind("rclick@", 0) == 0 || spec.rfind("drag@", 0) == 0 ||
             spec.rfind("hover@", 0) == 0)) {
            const usize colon = spec.find(':', at_sign);
            if (colon == std::string::npos) continue;
            const long number = std::strtol(spec.c_str() + at_sign + 1, nullptr, 10);
            aimed = [NSApp windowWithWindowNumber:number];
            if (aimed == nil) continue;
            spec = spec.substr(0, at_sign) + spec.substr(colon);
        }
        if (spec.rfind("drag:", 0) == 0 && aimed != nil) {
            // drag:FX1,FY1,FX2,FY2 - left button down at the first point,
            // dragged in 20 steps to the second, released there (a stroke).
            double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
            if (std::sscanf(spec.c_str() + 5, "%lf,%lf,%lf,%lf", &x1, &y1, &x2, &y2) != 4) continue;
            NSView* view = [aimed contentView];
            const NSRect content = [view bounds];
            const auto point = [&](double fx, double fy) {
                const NSPoint in_view = NSMakePoint(
                    fx * content.size.width,
                    [view isFlipped] ? fy * content.size.height : (1.0 - fy) * content.size.height);
                return [view convertPoint:in_view toView:nil];
            };
            const NSInteger number = [aimed windowNumber];
            NSWindow* window = aimed;
            const auto post = [number, window](NSEventType type, NSPoint at) {
                const NSPoint on_screen = [window convertPointToScreen:at];
                const CGFloat top = NSMaxY([[NSScreen screens][0] frame]);
                CGWarpMouseCursorPosition(CGPointMake(on_screen.x, top - on_screen.y));
                NSEvent* event = [NSEvent mouseEventWithType:type location:at modifierFlags:0
                                                   timestamp:[[NSProcessInfo processInfo] systemUptime]
                                                windowNumber:number context:nil eventNumber:0
                                                  clickCount:type == NSEventTypeLeftMouseDown ||
                                                              type == NSEventTypeLeftMouseUp ? 1 : 0
                                                    pressure:type == NSEventTypeLeftMouseUp ? 0.0f : 1.0f];
                if (event != nil) [NSApp postEvent:event atStart:NO];
            };
            const NSPoint from = point(x1, y1);
            const NSPoint to = point(x2, y2);
            post(NSEventTypeMouseMoved, from);
            post(NSEventTypeLeftMouseDown, from);
            for (int i = 1; i <= 20; ++i) {
                const NSPoint p = NSMakePoint(from.x + (to.x - from.x) * i / 20.0, from.y + (to.y - from.y) * i / 20.0);
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(i) * 30 * NSEC_PER_MSEC),
                               dispatch_get_main_queue(), ^{ post(NSEventTypeLeftMouseDragged, p); });
            }
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 21 * 30 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                post(NSEventTypeLeftMouseUp, to);
            });
            std::fprintf(stderr, "[vitreo] key-inject: drag %.3f,%.3f -> %.3f,%.3f window %ld\n", x1, y1, x2, y2,
                         static_cast<long>(number));
            continue;
        }
        const bool right_click = spec.rfind("rclick:", 0) == 0;
        const bool hover = spec.rfind("hover:", 0) == 0;
        if (hover) spec = "click:" + spec.substr(6);
        if ((spec.rfind("click:", 0) == 0 || right_click) && aimed != nil) {
            NSWindow* target = aimed;  // NOLINT(misc-shadow): the aimed window
            const std::string& token = spec;
            // click:FX,FY - a left click at that fraction of the content
            // area (0,0 top-left), resolution independent; rclick:FX,FY the
            // same with the right button.
            double fx = 0.0;
            double fy = 0.0;
            if (std::sscanf(token.c_str() + (right_click ? 7 : 6), "%lf,%lf", &fx, &fy) != 2) continue;
            const NSEventType down_type = right_click ? NSEventTypeRightMouseDown : NSEventTypeLeftMouseDown;
            const NSEventType up_type = right_click ? NSEventTypeRightMouseUp : NSEventTypeLeftMouseUp;
            NSView* view = [target contentView];
            const NSRect content = [view bounds];
            // FX,FY count from the top-left; a flipped view's y does too.
            const NSPoint in_view = NSMakePoint(
                fx * content.size.width,
                [view isFlipped] ? fy * content.size.height : (1.0 - fy) * content.size.height);
            // An NSEvent's location is in window coordinates (bottom-left).
            const NSPoint at = [view convertPoint:in_view toView:nil];
            // The host cursor goes there too: a guest that reads the cursor
            // position (GetCursorPos, its own drawn cursor) sees the click
            // where it lands. Global CG coordinates are top-left based.
            const NSPoint in_window = at;
            const NSPoint on_screen = [target convertPointToScreen:in_window];
            const CGFloat top = NSMaxY([[NSScreen screens][0] frame]);
            CGWarpMouseCursorPosition(CGPointMake(on_screen.x, top - on_screen.y));
            CGAssociateMouseAndMouseCursorPosition(true);
            const NSInteger number = [target windowNumber];
            const auto post_flags = [number](NSEventModifierFlags flags) {
                NSEvent* event = [NSEvent keyEventWithType:NSEventTypeFlagsChanged location:NSZeroPoint
                                             modifierFlags:flags timestamp:[[NSProcessInfo processInfo] systemUptime]
                                              windowNumber:number context:nil characters:@"" charactersIgnoringModifiers:@""
                                                 isARepeat:NO keyCode:56 /* kVK_Shift */];
                if (event != nil) [NSApp postEvent:event atStart:NO];
            };
            if (click_flags != 0) post_flags(click_flags);
            const auto post = [at, number, click_flags](NSEventType type) {
                NSEvent* event = [NSEvent mouseEventWithType:type
                                                    location:at
                                               modifierFlags:click_flags
                                                   timestamp:[[NSProcessInfo processInfo] systemUptime]
                                                windowNumber:number
                                                     context:nil
                                                 eventNumber:0
                                                  clickCount:type == NSEventTypeMouseMoved ? 0 : 1
                                                    pressure:(type == NSEventTypeLeftMouseDown ||
                                                              type == NSEventTypeRightMouseDown) ? 1.0f : 0.0f];
                if (event != nil) [NSApp postEvent:event atStart:NO];
            };
            post(NSEventTypeMouseMoved);
            if (hover) {
                // hover:FX,FY - only the pointer moves there (a submenu opens).
                std::fprintf(stderr, "[vitreo] key-inject: hover %.3f,%.3f window %ld\n", fx, fy,
                             static_cast<long>(number));
                continue;
            }
            post(down_type);
            // Released a few frames later, as a hand does: a widget that
            // acts on release after seeing the press in an earlier frame
            // misses a press and release delivered together.
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC),
                           dispatch_get_main_queue(), ^{
                               post(up_type);
                               if (click_flags != 0) post_flags(0);
                           });
            std::fprintf(stderr, "[vitreo] key-inject: %s %.3f,%.3f at %.0f,%.0f window %ld\n",
                         right_click ? "rclick" : "click", fx, fy, at.x, at.y, static_cast<long>(number));
            continue;
        }
        // [ctrl+|cmd+|shift+|alt+]...CODE - a key with modifiers held.
        NSEventModifierFlags flags = 0;
        std::string_view rest = token;
        for (bool more = true; more;) {
            more = false;
            for (const auto& [prefix, flag] :
                 {std::pair<std::string_view, NSEventModifierFlags>{"ctrl+", NSEventModifierFlagControl},
                  {"cmd+", NSEventModifierFlagCommand},
                  {"shift+", NSEventModifierFlagShift},
                  {"alt+", NSEventModifierFlagOption}}) {
                if (rest.rfind(prefix, 0) == 0) {
                    flags |= flag;
                    rest.remove_prefix(prefix.size());
                    more = true;
                }
            }
        }
        const std::string code_text(rest);
        char* end = nullptr;
        const long code = std::strtol(code_text.c_str(), &end, 10);
        if (end == code_text.c_str() || code < 0 || code > 0x7F || target == nil) continue;
        NSString* chars = code == 36 ? @"\r" : code == 49 ? @" " : code == 53 ? @"\x1b" : @"";
        // A real chord reaches AppKit as flagsChanged (modifier down), the
        // key, then flagsChanged (modifier up); the guest's key state
        // (GetKeyState, TranslateMessage's control characters) follows
        // those, so the injected chord posts them too.
        const auto post_flags = [&](NSEventModifierFlags held) {
            NSEvent* event = [NSEvent keyEventWithType:NSEventTypeFlagsChanged
                                              location:NSZeroPoint
                                         modifierFlags:held
                                             timestamp:[[NSProcessInfo processInfo] systemUptime]
                                          windowNumber:[target windowNumber]
                                               context:nil
                                            characters:@""
                                charactersIgnoringModifiers:@""
                                             isARepeat:NO
                                               keyCode:0];
            if (event != nil) [NSApp postEvent:event atStart:NO];
        };
        if (flags != 0) post_flags(flags);
        for (const NSEventType type : {NSEventTypeKeyDown, NSEventTypeKeyUp}) {
            NSEvent* event = [NSEvent keyEventWithType:type
                                              location:NSZeroPoint
                                         modifierFlags:flags
                                             timestamp:[[NSProcessInfo processInfo] systemUptime]
                                          windowNumber:[target windowNumber]
                                               context:nil
                                            characters:chars
                                charactersIgnoringModifiers:chars
                                             isARepeat:NO
                                               keyCode:static_cast<unsigned short>(code)];
            if (event != nil) [NSApp postEvent:event atStart:NO];
        }
        if (flags != 0) post_flags(0);
        std::fprintf(stderr, "[vitreo] key-inject: key %ld flags=0x%lx to window %ld\n", code,
                     static_cast<unsigned long>(flags), static_cast<long>([target windowNumber]));
    }
}

}  // namespace

/// The injection file is read by the guest's message pump, which does not
/// run while AppKit runs a modal panel (NSOpenPanel, NSAlert) or tracks a
/// menu. A repeating timer in those run-loop modes only reads it there.
void vtr_install_key_inject_modal_timer() {
    static bool installed = false;
    if (installed || ![NSThread isMainThread]) return;
    installed = true;
    NSTimer* timer = [NSTimer timerWithTimeInterval:0.25
                                            repeats:YES
                                              block:^(NSTimer*) { post_injected_keys(); }];
    [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSModalPanelRunLoopMode];
    [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSEventTrackingRunLoopMode];
}

/// Non-zero while a native popup menu (TrackPopupMenu) tracks on the main
/// thread (cocoa_popup_menu.mm). Its event loop reads the mouse itself; a
/// guest thread's message pump that hops here meanwhile must not dequeue
/// those events, or the menu never sees the pointer.
extern std::atomic<int> g_vtr_popup_menu_tracking;

bool CocoaBridge::pump_drain_native_events(MessageQueue& queue) {
    if (g_vtr_popup_menu_tracking.load(std::memory_order_acquire) > 0) return false;
    post_injected_keys();
    // Drain all pending NSEvents and translate to WM_ messages (non-blocking).
    bool saw_input = false;
    for (;;) {
        @autoreleasepool {
            NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                untilDate:[NSDate distantPast]
                                                   inMode:NSDefaultRunLoopMode
                                                  dequeue:YES];
            if (!event) break;
            if (vtr_consume_main_wake_event((__bridge void*)event)) {
                // The event only exists so this wait returns. The worker
                // that posted it is still on the queue; run it before
                // parking in nextEvent again. A queued event makes
                // nextEvent return without running perform-blocks.
                vtr_drain_main_work();
                continue;
            }
            saw_input = true;

            pump_note_event_age(event);

            // The performance overlay's ⌥⌘P belongs to neither AppKit nor
            // the guest.
            if (vtr_perf_overlay_consume_key_event((__bridge void*)event)) continue;

            // Let AppKit handle the event first (for window chrome, menus, etc.)
            [NSApp sendEvent:event];
            reassert_cursor_for_mouse_event((__bridge void*)event);

            pump_translate_event((__bridge void*)event, queue);
            pump_release_consumed_buttons((__bridge void*)event, queue);
        }
    }
    return saw_input;
}

void CocoaBridge::pump_release_consumed_buttons(void* ns_event, MessageQueue& queue, bool wait_path) {
    // A native control's mouse-down (NSTableView, NSButton, a slider) runs
    // AppKit's tracking loop inside sendEvent:, which dequeues the
    // matching mouse-up itself, so the pump never translated it: the guest
    // saw a button go down and never come up -- no WM_LBUTTONUP, MK_LBUTTON
    // left in every later message's wParam, GetKeyState(VK_LBUTTON) still
    // down. Windows updates the button state when the release happens
    // (Learn "About Mouse Input": wParam carries the real button state), so
    // when the button is no longer down after sendEvent: returned and no
    // release is waiting in the queue, translate that release now.
    NSEvent* event = (__bridge NSEvent*)ns_event;
    u32 bit = 0;
    NSEventType up_type = NSEventTypeLeftMouseUp;
    switch ([event type]) {
    case NSEventTypeLeftMouseDown: bit = 1u; up_type = NSEventTypeLeftMouseUp; break;
    case NSEventTypeRightMouseDown: bit = 2u; up_type = NSEventTypeRightMouseUp; break;
    default: return;
    }
    if ((m_mouse_buttons & bit) == 0) return;
    if (([NSEvent pressedMouseButtons] & bit) != 0) return;
    NSEvent* pending = [NSApp nextEventMatchingMask:NSEventMaskFromType(up_type)
                                          untilDate:[NSDate distantPast]
                                             inMode:NSDefaultRunLoopMode
                                            dequeue:NO];
    if (pending != nil) return;
    NSEvent* up = [NSEvent mouseEventWithType:up_type
                                     location:[event locationInWindow]
                                modifierFlags:[event modifierFlags]
                                    timestamp:[[NSProcessInfo processInfo] systemUptime]
                                 windowNumber:[event windowNumber]
                                      context:nil
                                  eventNumber:[event eventNumber]
                                   clickCount:[event clickCount]
                                     pressure:0.0f];
    if (up == nil) return;
    if (diag::input_diag()) {
        std::fprintf(stderr, "[input] button 0x%x released inside an AppKit tracking loop\n", bit);
    }
    if (wait_path) wait_translate_event((__bridge void*)up, queue);
    else pump_translate_event((__bridge void*)up, queue);
    m_released_by_tracking |= bit;
}

void CocoaBridge::pump_translate_event(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    // Translate select events into WM_ messages for guest code
    switch ([event type]) {
        case NSEventTypeLeftMouseDown: {
            pump_left_mouse_down(ns_event, queue);
            break;
        }
        case NSEventTypeLeftMouseUp: {
            pump_left_mouse_up(ns_event, queue);
            break;
        }
        case NSEventTypeRightMouseDown: {
            pump_right_mouse_down(ns_event, queue);
            break;
        }
        case NSEventTypeRightMouseUp: {
            pump_right_mouse_up(ns_event, queue);
            break;
        }
        case NSEventTypeLeftMouseDragged:
        case NSEventTypeRightMouseDragged:
        case NSEventTypeMouseMoved: {
            pump_mouse_moved(ns_event, queue);
            break;
        }
        case NSEventTypeScrollWheel: {
            translate_scroll_wheel((__bridge void*)event, queue);
            break;
        }
        case NSEventTypeKeyDown: {
            pump_key_down(ns_event, queue);
            break;
        }
        case NSEventTypeKeyUp: {
            pump_key_up(ns_event, queue);
            break;
        }
        case NSEventTypeFlagsChanged: {
            pump_flags_changed(ns_event, queue);
            break;
        }
        default:
            break;
    }
}

void CocoaBridge::pump_left_mouse_down(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    // A Win32 button's view translated this click itself
    // (post_button_mouse_message).
    if (m_button_consumed_mouse_down == ns_event) {
        m_button_consumed_mouse_down = nullptr;
        return;
    }
    NSWindow* win = [event window];
    HWND target = find_hwnd_for_window(win);
    if (native_chrome_mouse_event((__bridge void*)event, target)) return;
    // Every mouse-down, before any early-out. The drag
    // path has two silent drops (unknown window, and a
    // failed point mapping) and a click that dies in
    // either is indistinguishable from a click that never
    // happened.
    if (diag::input_diag()) {
        std::fprintf(stderr,
            "[input] mousedown(A) win=%p hwnd=0x%x\n",
            (void*)win, static_cast<unsigned>(target));
    }
    if (target != NULL_HWND) {
        NSPoint loc = [event locationInWindow];
        // Convert to content view coordinates (VtrContentView is flipped,
        // so viewLoc.y is already top-down like Win32)
        i32 winX = 0;
        i32 winY = 0;
        {
            bool clamp = false;
            auto wit = m_windows.find(target);
            if (wit != m_windows.end()) clamp = wit->second.fullscreen;
            if (!map_native_mouse_point(win, loc, winX, winY,
                                        clamp)) {
                if (diag::input_diag()) {
                    std::fprintf(stderr,
                        "[input] mousedown map FAILED "
                        "hwnd=0x%x\n",
                        static_cast<unsigned>(target));
                }
                return;
            }
        }
        note_native_mouse_motion(winX, winY, (__bridge void*)event, target);
        if (perform_guest_frame_mouse_down(
                (__bridge void*)event, target, winX,
                winY)) {
            return;
        }
        MSG msg{};
        msg.hwnd    = target;
        // AppKit already applies the system double-click
        // interval and slop, so clickCount==2 is exactly
        // Win32's double-click condition. A window class
        // that registers CS_DBLCLKS uses this to select
        // every same-type unit on screen.
        bool dbl = false;
        if ([event clickCount] == 2) {
            auto wit = m_windows.find(target);
            dbl = (wit != m_windows.end() && wit->second.wants_dblclk);
        }
        msg.message = dbl ? WM::LBUTTONDBLCLK : WM::LBUTTONDOWN;
        msg.wParam  = MK_LBUTTON | mouse_modifier_flags(event);
        msg.lParam  = ((static_cast<u32>(winY) & 0xFFFF) << 16)
                    | (static_cast<u32>(winX) & 0xFFFF);
        m_mouse_buttons |= 1; // track left-down
        note_native_mouse_button_transition(0x01, true, target);
        post_client_mouse_message(queue, msg.hwnd, msg.message,
                                  msg.wParam, msg.lParam);
    }
}

void CocoaBridge::pump_left_mouse_up(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    HWND target = find_hwnd_for_window(win);
    if (native_chrome_mouse_event((__bridge void*)event, target)) return;
    if (diag::input_diag()) {
        std::fprintf(stderr,
            "[input] mouseup(A) win=%p hwnd=0x%x cap=0x%x\n",
            (void*)win, static_cast<unsigned>(target),
            m_mouse_capture_hwnd.load(std::memory_order_acquire));
    }
    if ((m_mouse_buttons & 1u) == 0 && (m_released_by_tracking & 1u) != 0) {
        m_released_by_tracking &= ~1u;  // already translated
        return;
    }
    m_released_by_tracking &= ~1u;
    if (target != NULL_HWND) {
        NSPoint loc = [event locationInWindow];
        m_mouse_buttons &= ~1u;
        i32 winX = 0;
        i32 winY = 0;
        {
            bool clamp = false;
            auto wit = m_windows.find(target);
            if (wit != m_windows.end()) clamp = wit->second.fullscreen;
            if (!map_native_mouse_point(win, loc, winX, winY,
                                        clamp)) {
                if (diag::input_diag()) {
                    std::fprintf(stderr,
                        "[input] mousedown map FAILED "
                        "hwnd=0x%x\n",
                        static_cast<unsigned>(target));
                }
                return;
            }
        }
        note_native_mouse_motion(winX, winY, (__bridge void*)event, target);
        note_native_mouse_button_transition(0x01, false, target);
        MSG msg{};
        msg.hwnd    = target;
        msg.message = WM::LBUTTONUP;
        msg.wParam  = static_cast<u64>(m_mouse_buttons & 0x3)
                    | mouse_modifier_flags(event);
        msg.lParam  = ((static_cast<u32>(winY) & 0xFFFF) << 16)
                    | (static_cast<u32>(winX) & 0xFFFF);
        post_client_mouse_message(queue, msg.hwnd, msg.message,
                                  msg.wParam, msg.lParam);
    }
}

void CocoaBridge::pump_right_mouse_down(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    HWND target = find_hwnd_for_window(win);
    if (native_chrome_mouse_event((__bridge void*)event, target)) return;
    if (target != NULL_HWND) {
        NSPoint loc = [event locationInWindow];
        i32 winX = 0;
        i32 winY = 0;
        {
            bool clamp = false;
            auto wit = m_windows.find(target);
            if (wit != m_windows.end()) clamp = wit->second.fullscreen;
            if (!map_native_mouse_point(win, loc, winX, winY,
                                        clamp)) {
                if (diag::input_diag()) {
                    std::fprintf(stderr,
                        "[input] mousedown map FAILED "
                        "hwnd=0x%x\n",
                        static_cast<unsigned>(target));
                }
                return;
            }
        }
        note_native_mouse_motion(winX, winY, (__bridge void*)event, target);
        MSG msg{};
        msg.hwnd    = target;
        msg.message = WM::RBUTTONDOWN;
        msg.wParam  = MK_RBUTTON | mouse_modifier_flags(event);
        msg.lParam  = ((static_cast<u32>(winY) & 0xFFFF) << 16)
                    | (static_cast<u32>(winX) & 0xFFFF);
        m_mouse_buttons |= 2; // track right-down
        note_native_mouse_button_transition(0x02, true, target);
        post_client_mouse_message(queue, msg.hwnd, msg.message,
                                  msg.wParam, msg.lParam);
    }
}

void CocoaBridge::pump_right_mouse_up(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    HWND target = find_hwnd_for_window(win);
    if (native_chrome_mouse_event((__bridge void*)event, target)) return;
    if ((m_mouse_buttons & 2u) == 0 && (m_released_by_tracking & 2u) != 0) {
        m_released_by_tracking &= ~2u;  // already translated
        return;
    }
    m_released_by_tracking &= ~2u;
    if (target != NULL_HWND) {
        NSPoint loc = [event locationInWindow];
        m_mouse_buttons &= ~2u;
        i32 winX = 0;
        i32 winY = 0;
        {
            bool clamp = false;
            auto wit = m_windows.find(target);
            if (wit != m_windows.end()) clamp = wit->second.fullscreen;
            if (!map_native_mouse_point(win, loc, winX, winY,
                                        clamp)) {
                if (diag::input_diag()) {
                    std::fprintf(stderr,
                        "[input] mousedown map FAILED "
                        "hwnd=0x%x\n",
                        static_cast<unsigned>(target));
                }
                return;
            }
        }
        note_native_mouse_motion(winX, winY, (__bridge void*)event, target);
        note_native_mouse_button_transition(0x02, false, target);
        MSG msg{};
        msg.hwnd    = target;
        msg.message = WM::RBUTTONUP;
        msg.wParam  = static_cast<u64>(m_mouse_buttons & 0x3)
                    | mouse_modifier_flags(event);
        msg.lParam  = ((static_cast<u32>(winY) & 0xFFFF) << 16)
                    | (static_cast<u32>(winX) & 0xFFFF);
        post_client_mouse_message(queue, msg.hwnd, msg.message,
                                  msg.wParam, msg.lParam);
    }
}

void CocoaBridge::pump_mouse_moved(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    HWND target = find_hwnd_for_window(win);
    if (native_chrome_mouse_event((__bridge void*)event, target)) return;
    if (target == NULL_HWND) {
        note_offwindow_mouse_motion((__bridge void*)event);
        return;
    }
    {
        NSPoint loc = [event locationInWindow];
        i32 winX = 0;
        i32 winY = 0;
        {
            bool clamp = false;
            auto wit = m_windows.find(target);
            if (wit != m_windows.end()) clamp = wit->second.fullscreen;
            if (!map_native_mouse_point(win, loc, winX, winY,
                                        clamp)) {
                if (diag::input_diag()) {
                    std::fprintf(stderr,
                        "[input] mousedown map FAILED "
                        "hwnd=0x%x\n",
                        static_cast<unsigned>(target));
                }
                return;
            }
        }
        note_native_mouse_motion(winX, winY, (__bridge void*)event, target);
        // Use internally tracked button state -- macOS
        // reports MouseMoved even while buttons are held.
        u64 mk = static_cast<u64>(m_mouse_buttons & 0x3) | mouse_modifier_flags(event);
        // Coalesce: remove any prior WM_MOUSEMOVE for
        // this hwnd so only the latest position is queued.
        // Real Windows never queues duplicate mouse-moves.
        queue.remove_by_type(target, WM::MOUSEMOVE);
        MSG msg{};
        msg.hwnd    = target;
        msg.message = WM::MOUSEMOVE;
        msg.wParam  = mk;
        msg.lParam  = ((static_cast<u32>(winY) & 0xFFFF) << 16)
                    | (static_cast<u32>(winX) & 0xFFFF);
        post_client_mouse_message(queue, msg.hwnd, msg.message,
                                  msg.wParam, msg.lParam);
    }
}

void CocoaBridge::pump_key_down(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    HWND target = keyboard_target(find_hwnd_for_window(win));
    static const bool latency = std::getenv("VITREO_INPUT_LATENCY") != nullptr;
    if (latency) {
        std::fprintf(stderr, "[input-native] hwnd=0x%x code=%u age_ms=%.1f\n",
                     target, (unsigned)[event keyCode],
                     ([NSProcessInfo processInfo].systemUptime - event.timestamp) * 1000.0);
    }
    // Let AppKit own keystrokes while a native EDIT/RichEdit
    // editor is focused (see vtr_native_text_editor_focused).
    if (target != NULL_HWND &&
        (!vtr_native_text_editor_focused(win) ||
         native_editor_key_to_guest((__bridge void*)win, ns_event))) {
        MSG msg{};
        msg.hwnd    = target;
        msg.wParam  = map_native_keycode_to_windows_vk([event keyCode]);
        msg.message = vtr_key_message(true, static_cast<u32>(msg.wParam), [event modifierFlags]);
        if (diag::input_diag() ||
            diag::focus_diag()) {
            std::fprintf(stderr,
                "[input] keyDown hwnd=0x%x native=%u vk=0x%02llx "
                "focus=0x%x mods=0x%llx\n",
                msg.hwnd,
                (unsigned)[event keyCode],
                (unsigned long long)msg.wParam,
                keyboard_focus_hwnd(),
                (unsigned long long)[event modifierFlags]);
        }
        if (msg.wParam != 0) {
            const bool was_down = native_key_is_down(
                static_cast<u32>(msg.wParam));
            msg.lParam = key_message_lparam(
                static_cast<u32>(msg.wParam), [event modifierFlags],
                true, was_down);
            note_native_key_transition(
                static_cast<u32>(msg.wParam), true,
                [event isARepeat]);
            msg.time = static_cast<u32>(continuous_tick_count_ms());
            queue.post_input(msg);
        }
    }
}

void CocoaBridge::pump_key_up(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    HWND target = keyboard_target(find_hwnd_for_window(win));
    if (target != NULL_HWND &&
        (!vtr_native_text_editor_focused(win) ||
         native_editor_key_to_guest((__bridge void*)win, ns_event))) {
        MSG msg{};
        msg.hwnd    = target;
        msg.wParam  = map_native_keycode_to_windows_vk([event keyCode]);
        msg.message = vtr_key_message(false, static_cast<u32>(msg.wParam), [event modifierFlags]);
        if (msg.wParam != 0) {
            msg.lParam = key_message_lparam(
                static_cast<u32>(msg.wParam), [event modifierFlags],
                false, true);
            note_native_key_transition(static_cast<u32>(msg.wParam), false);
            msg.time = static_cast<u32>(continuous_tick_count_ms());
            queue.post_input(msg);
        }
    }
}

void CocoaBridge::pump_flags_changed(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    // macOS reports modifier press/release as flagsChanged
    // rather than keyDown/keyUp, so without this Windows
    // never sees VK_SHIFT/VK_CONTROL/VK_MENU go down or up.
    // These events frequently carry no window, so fall back
    // to the key window the way keyboard focus works.
    NSWindow* win = [event window];
    if (!win) win = [NSApp keyWindow];
    HWND target = keyboard_target(find_hwnd_for_window(win));
    if (target != NULL_HWND) {
        post_modifier_transitions(target, [event modifierFlags], queue);
    }
}

void CocoaBridge::pump_flush_pending_activation(HWND pending_activation) {
    const HWND preferred =
        m_preferred_key_hwnd.load(std::memory_order_acquire);
    // Do not flush a pending makeKey for a non-preferred top-level --
    // that reintroduces sibling key thrash after resign gaps.
    if (preferred != NULL_HWND && preferred != pending_activation) {
        HWND expected_activation = pending_activation;
        m_pending_activation_hwnd.compare_exchange_strong(
            expected_activation, NULL_HWND,
            std::memory_order_acq_rel);
    } else if (![NSApp isActive]) {
        // Do not activateIgnoringOtherApps every pump tick while
        // another host app is frontmost -- that posts WM_KILLFOCUS /
        // WM_SETFOCUS storms and steals the user's focus.
        // Keep pending so a later genuine activation can finish.
        //
        // Except for the start grant: a process launched by the
        // foreground one (Learn SetForegroundWindow) asks again,
        // because on macOS 14+ the launcher has to yield first, and it
        // can only while it is active. Activation there is a request
        // the system grants only to a yielded-to app, so asking cannot
        // steal focus; at most every 250 ms. Windows decides a request
        // once. The time here is for a launcher that is busy or closing; a
        // refusal older than that must not turn into the foreground when
        // the user goes back to the launcher.
        if (m_holds_start_grant.load(std::memory_order_acquire)) {
            if (@available(macOS 14.0, *)) {
                constexpr CFAbsoluteTime kAskFor = 10;
                static CFAbsoluteTime last_request = 0;
                const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
                if (std::exchange(m_foreground_asked_for, pending_activation) !=
                    pending_activation) {
                    m_foreground_asked_since = now;
                }
                if (now - last_request >= 0.25 && now - m_foreground_asked_since < kAskFor) {
                    last_request = now;
                    [NSApp activate];
                    request_foreground_yield();
                }
            }
        }
    } else {
        // Consume before entering AppKit: ordering may re-enter the
        // run loop, and a refused activation must not be retried on
        // every pump tick. A later explicit activation can enqueue
        // a new request; native callbacks remain the source of truth
        // for whether this window actually became key.
        HWND expected_activation = pending_activation;
        const bool consumed =
            m_pending_activation_hwnd.compare_exchange_strong(
                expected_activation, NULL_HWND,
                std::memory_order_acq_rel);
        auto pending_it = m_windows.find(pending_activation);
        if (consumed && pending_it != m_windows.end() &&
            pending_it->second.ns_window) {
            NSWindow* pending_window = reinterpret_cast<NSWindow*>(
                pending_it->second.ns_window);
            if (![pending_window isKeyWindow] &&
                [pending_window canBecomeKeyWindow]) {
                [pending_window makeKeyAndOrderFront:nil];
            }
            if ([pending_window isKeyWindow]) {
                on_native_window_became_key(pending_activation);
            }
        }
    }
}

void CocoaBridge::pump_events(MessageQueue& queue) {
    if (diag::win_diag()) {
        pump_dump_control_frames();
    }

    // Fast bail: if NSApplication hasn't been initialized yet (no CreateWindow
    // or other windowing call), there's nothing to pump.  This avoids the
    // expensive dispatch_sync roundtrip for pure console/extraction apps.
    if (!m_app_initialized) {
        return;
    }
    // Teardown: never block a worker on the main run loop -- execute_pe joins
    // those workers from the main thread after begin_shutdown().
    if (m_shutdown.load(std::memory_order_acquire)) {
        return;
    }

    // Measured from here rather than function entry: the two bails above are
    // the uninteresting cases, and counting them would dilute the histogram
    // that has to answer "does pumping stall the guest loop".
    perf::count(perf::Counter::pump_calls);
    perf::Span pump_span(perf::Hist::pump_duration);

    // During live resize the main thread is inside AppKit's tracking loop.
    // Any sync dispatch would stall the guest thread waiting for the tracking
    // loop to finish.  Skip entirely -- windowDidResize posts WM_SIZE/WM_PAINT
    // directly to the queue, and the NSTimer blits pending pixels to the layer.
    if (m_in_live_resize.load(std::memory_order_relaxed)) {
        return;
    }
    // The block that drains Cocoa events and translates them into WM_ messages.
    dispatch_block_t blk = ^{
        // A queued worker pump can run inside nextEventMatchingMask's nested
        // run loop too. Leave its wake event for the enclosing native wait.
        if (native_event_wait_depth != 0) return;
        NativeEventDispatchScope dispatching;
        if (!dispatching.acquired) return;
        ensure_app_initialized();

        pump_bind_queue(queue);

        const bool saw_input = pump_drain_native_events(queue);

        const HWND pending_activation =
            m_pending_activation_hwnd.load(std::memory_order_acquire);
        if (pending_activation != NULL_HWND) {
            pump_flush_pending_activation(pending_activation);
        }

        // ClipCursor is enforced from the mouse-move monitors. Doing it on
        // every pump called CGWarpMouseCursorPosition on this thread, which
        // blocked drawable recycle and every guest hop waiting here.

        // Window maintenance stays on the AppKit service loop, and only when
        // something happened or the chrome has not been updated for a while.
        // Doing it on every idle slice -- and inside a worker hop -- walks
        // every NSWindow on the guest's frame thread.
        if (!vtr_sync_main_hop_active()) {
            static CFAbsoluteTime last_window_update = 0;
            const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
            if (saw_input || now - last_window_update >= 0.1) {
                last_window_update = now;
                [NSApp updateWindows];
            }
        }
    };
    // Use dispatch_sync for minimum overhead -- this fires every ~1000
    // instructions and must be fast.  We already early-return when
    // m_in_live_resize is true, so we will never hit the case where
    // [NSApp sendEvent:] enters a tracking loop inside this block.
    if ([NSThread isMainThread]) {
        blk();
    } else {
        // Measured separately because this is the expensive shape: the main
        // thread only services the dispatch queue when it reaches
        // nextEventMatchingMask, which its GetMessage loop does every ~16 ms.
        // A worker blocked here waits for that, so a burst of worker-thread UI
        // calls costs ~16 ms each no matter how little work the block does.
        perf::count(perf::Counter::pump_cross_thread);
        perf::Span wait_span(perf::Hist::pump_cross_thread_wait);
        // CFRunLoopPerformBlock + wake, with bailout on live-resize *or*
        // process teardown so a worker cannot deadlock against main-thread
        // wait_for_threads after guest ExitProcess/crash.
        const auto hop_t0 = std::chrono::steady_clock::now();
        vtr_run_on_main_sync_bailout(blk, m_in_live_resize, &m_shutdown);
        log_long_host_wait("pump-main-hop", hop_t0);
    }
}

// =============================================================================
// Event Wait
// =============================================================================

void CocoaBridge::wait_events(MessageQueue& queue, u32 timeout_ms) {
    (void)wait_events_impl(queue, timeout_ms, {});
}

bool CocoaBridge::wait_events(MessageQueue& queue, u32 timeout_ms,
                              std::function<bool()> ready) {
    return wait_events_impl(queue, timeout_ms, std::move(ready));
}

bool CocoaBridge::wait_events_waited(MessageQueue& queue, u32 timeout_ms) {
    return wait_events_impl(queue, timeout_ms, {});
}

void CocoaBridge::wait_bind_queue(MessageQueue& queue) {
    // Update all window delegates and button handlers with the current
    // queue pointer so that delegate callbacks (windowDidResize, etc.)
    // can post messages directly into the guest message queue.
    for (auto& [hwnd, state] : m_windows) {
        if (state.ns_delegate) {
            VtrWindowDelegate* del = reinterpret_cast<VtrWindowDelegate*>(state.ns_delegate);
            del.queue = &queue;
        }
        for (void* handler_ptr : state.button_handlers) {
            VtrButtonHandler* handler = (__bridge VtrButtonHandler*)handler_ptr;
            handler.queue = &queue;
        }
    }

    // Update menu item handlers with the current queue pointer.
    if (NSMutableArray* handlers = vtr_menu_handlers()) {
        for (VtrMenuItemHandler* handler in handlers) {
            handler.queue = &queue;
        }
    }
}

void CocoaBridge::wait_translate_event(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    switch ([event type]) {
    case NSEventTypeLeftMouseDown: {
        wait_left_mouse_down(ns_event, queue);
        break;
    }
    case NSEventTypeLeftMouseUp: {
        wait_left_mouse_up(ns_event, queue);
        break;
    }
    case NSEventTypeRightMouseDown: {
        wait_right_mouse_down(ns_event, queue);
        break;
    }
    case NSEventTypeRightMouseUp: {
        wait_right_mouse_up(ns_event, queue);
        break;
    }
    case NSEventTypeLeftMouseDragged:
    case NSEventTypeRightMouseDragged:
    case NSEventTypeMouseMoved: {
        wait_mouse_moved(ns_event, queue);
        break;
    }
    case NSEventTypeScrollWheel: {
        translate_scroll_wheel((__bridge void*)event, queue);
        break;
    }
    case NSEventTypeKeyDown: {
        wait_key_down(ns_event, queue);
        break;
    }
    case NSEventTypeFlagsChanged: {
        wait_flags_changed(ns_event, queue);
        break;
    }
    case NSEventTypeKeyUp: {
        wait_key_up(ns_event, queue);
        break;
    }
    default:
        break;
    }
}

void CocoaBridge::wait_left_mouse_down(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    // A Win32 button's view translated this click itself
    // (post_button_mouse_message).
    if (m_button_consumed_mouse_down == ns_event) {
        m_button_consumed_mouse_down = nullptr;
        return;
    }
    NSWindow* win = [event window];
    HWND target = find_hwnd_for_window(win);
    if (native_chrome_mouse_event((__bridge void*)event, target)) return;
    if (diag::input_diag()) {
        std::fprintf(stderr,
            "[input] mousedown(B) win=%p hwnd=0x%x\n",
            (void*)win, static_cast<unsigned>(target));
    }
    if (target != NULL_HWND) {
        NSPoint loc = [event locationInWindow];
        i32 winX = 0;
        i32 winY = 0;
        {
            bool clamp = false;
            auto wit = m_windows.find(target);
            if (wit != m_windows.end()) clamp = wit->second.fullscreen;
            if (!map_native_mouse_point(win, loc, winX, winY,
                                        clamp)) {
                if (diag::input_diag()) {
                    std::fprintf(stderr,
                        "[input] mousedown map FAILED "
                        "hwnd=0x%x\n",
                        static_cast<unsigned>(target));
                }
                return;
            }
        }
        note_native_mouse_motion(winX, winY, (__bridge void*)event, target);
        if (perform_guest_frame_mouse_down(
                (__bridge void*)event, target, winX, winY)) {
            return;
        }
        MSG msg{};
        msg.hwnd    = target;
        // Same CS_DBLCLKS handling as the pump_events path --
        // both drains must agree or double-clicks vanish
        // whenever the guest happens to be blocking.
        bool dbl = false;
        if ([event clickCount] == 2) {
            auto wit = m_windows.find(target);
            dbl = (wit != m_windows.end() && wit->second.wants_dblclk);
        }
        msg.message = dbl ? WM::LBUTTONDBLCLK : WM::LBUTTONDOWN;
        msg.wParam  = MK_LBUTTON | mouse_modifier_flags(event);
        msg.lParam  = ((static_cast<vitreo::u32>(winY) & 0xFFFF) << 16)
                  | (static_cast<vitreo::u32>(winX) & 0xFFFF);
        m_mouse_buttons |= 1; // track left-down
        note_native_mouse_button_transition(0x01, true, target);
        post_client_mouse_message(queue, msg.hwnd, msg.message,
                                  msg.wParam, msg.lParam);
    }
}

void CocoaBridge::wait_left_mouse_up(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    HWND target = find_hwnd_for_window(win);
    if (native_chrome_mouse_event((__bridge void*)event, target)) return;
    if (diag::input_diag()) {
        std::fprintf(stderr,
            "[input] mouseup(B) win=%p hwnd=0x%x cap=0x%x\n",
            (void*)win, static_cast<unsigned>(target),
            m_mouse_capture_hwnd.load(std::memory_order_acquire));
    }
    if ((m_mouse_buttons & 1u) == 0 && (m_released_by_tracking & 1u) != 0) {
        m_released_by_tracking &= ~1u;  // already translated
        return;
    }
    m_released_by_tracking &= ~1u;
    if (target != NULL_HWND) {
        NSPoint loc = [event locationInWindow];
        m_mouse_buttons &= ~1u;
        i32 winX = 0;
        i32 winY = 0;
        {
            bool clamp = false;
            auto wit = m_windows.find(target);
            if (wit != m_windows.end()) clamp = wit->second.fullscreen;
            if (!map_native_mouse_point(win, loc, winX, winY,
                                        clamp)) {
                if (diag::input_diag()) {
                    std::fprintf(stderr,
                        "[input] mousedown map FAILED "
                        "hwnd=0x%x\n",
                        static_cast<unsigned>(target));
                }
                return;
            }
        }
        note_native_mouse_motion(winX, winY, (__bridge void*)event, target);
        note_native_mouse_button_transition(0x01, false, target);
        MSG msg{};
        msg.hwnd    = target;
        msg.message = WM::LBUTTONUP;
        msg.wParam  = static_cast<vitreo::u64>(m_mouse_buttons & 0x3)
                    | mouse_modifier_flags(event);
        msg.lParam  = ((static_cast<vitreo::u32>(winY) & 0xFFFF) << 16)
                  | (static_cast<vitreo::u32>(winX) & 0xFFFF);
        post_client_mouse_message(queue, msg.hwnd, msg.message,
                                  msg.wParam, msg.lParam);
    }
}

void CocoaBridge::wait_right_mouse_down(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    HWND target = find_hwnd_for_window(win);
    if (native_chrome_mouse_event((__bridge void*)event, target)) return;
    if (target != NULL_HWND) {
        NSPoint loc = [event locationInWindow];
        i32 winX = 0;
        i32 winY = 0;
        {
            bool clamp = false;
            auto wit = m_windows.find(target);
            if (wit != m_windows.end()) clamp = wit->second.fullscreen;
            if (!map_native_mouse_point(win, loc, winX, winY,
                                        clamp)) {
                if (diag::input_diag()) {
                    std::fprintf(stderr,
                        "[input] mousedown map FAILED "
                        "hwnd=0x%x\n",
                        static_cast<unsigned>(target));
                }
                return;
            }
        }
        note_native_mouse_motion(winX, winY, (__bridge void*)event, target);
        MSG msg{};
        msg.hwnd    = target;
        msg.message = WM::RBUTTONDOWN;
        msg.wParam  = MK_RBUTTON | mouse_modifier_flags(event);
        msg.lParam  = ((static_cast<vitreo::u32>(winY) & 0xFFFF) << 16)
                  | (static_cast<vitreo::u32>(winX) & 0xFFFF);
        m_mouse_buttons |= 2; // track right-down
        note_native_mouse_button_transition(0x02, true, target);
        post_client_mouse_message(queue, msg.hwnd, msg.message,
                                  msg.wParam, msg.lParam);
    }
}

void CocoaBridge::wait_right_mouse_up(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    HWND target = find_hwnd_for_window(win);
    if (native_chrome_mouse_event((__bridge void*)event, target)) return;
    if ((m_mouse_buttons & 2u) == 0 && (m_released_by_tracking & 2u) != 0) {
        m_released_by_tracking &= ~2u;  // already translated
        return;
    }
    m_released_by_tracking &= ~2u;
    if (target != NULL_HWND) {
        NSPoint loc = [event locationInWindow];
        m_mouse_buttons &= ~2u;
        i32 winX = 0;
        i32 winY = 0;
        {
            bool clamp = false;
            auto wit = m_windows.find(target);
            if (wit != m_windows.end()) clamp = wit->second.fullscreen;
            if (!map_native_mouse_point(win, loc, winX, winY,
                                        clamp)) {
                if (diag::input_diag()) {
                    std::fprintf(stderr,
                        "[input] mousedown map FAILED "
                        "hwnd=0x%x\n",
                        static_cast<unsigned>(target));
                }
                return;
            }
        }
        note_native_mouse_motion(winX, winY, (__bridge void*)event, target);
        note_native_mouse_button_transition(0x02, false, target);
        MSG msg{};
        msg.hwnd    = target;
        msg.message = WM::RBUTTONUP;
        msg.wParam  = static_cast<vitreo::u64>(m_mouse_buttons & 0x3)
                    | mouse_modifier_flags(event);
        msg.lParam  = ((static_cast<vitreo::u32>(winY) & 0xFFFF) << 16)
                  | (static_cast<vitreo::u32>(winX) & 0xFFFF);
        post_client_mouse_message(queue, msg.hwnd, msg.message,
                                  msg.wParam, msg.lParam);
    }
}

void CocoaBridge::wait_mouse_moved(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    // A drag delivered while AppKit is resizing the window
    // belongs to the resize gesture, not to the guest. AppKit
    // handles the border drag itself and still routes the
    // events through the normal queue, so without this guard
    // the guest ALSO sees them as client input.
    //
    // Dragging the window corner selected every label in the page,
    // because the renderer received the gesture as a
    // click-and-drag text selection while AppKit was resizing.
    //
    // Scoped to drags/moves: a plain click is not part of a
    // sizing gesture, and inLiveResize is false by then anyway.
    if (win != nil && [win inLiveResize]) {
        return;
    }
    HWND target = find_hwnd_for_window(win);
    if (native_chrome_mouse_event((__bridge void*)event, target)) return;
    if (target == NULL_HWND) {
        note_offwindow_mouse_motion((__bridge void*)event);
        return;
    }
    {
        NSPoint loc = [event locationInWindow];
        i32 winX = 0;
        i32 winY = 0;
        {
            bool clamp = false;
            auto wit = m_windows.find(target);
            if (wit != m_windows.end()) clamp = wit->second.fullscreen;
            if (!map_native_mouse_point(win, loc, winX, winY,
                                        clamp)) {
                if (diag::input_diag()) {
                    std::fprintf(stderr,
                        "[input] mousedown map FAILED "
                        "hwnd=0x%x\n",
                        static_cast<unsigned>(target));
                }
                return;
            }
        }
        note_native_mouse_motion(winX, winY, (__bridge void*)event, target);
        // Use internally tracked button state -- macOS
        // reports MouseMoved even while buttons are held.
        vitreo::u64 mk = static_cast<vitreo::u64>(m_mouse_buttons & 0x3)
                       | mouse_modifier_flags(event);
        // Match pump_events and Windows' input queue: when
        // mouse input arrives faster than the thread consumes
        // it, retain only the newest move for this window.
        queue.remove_by_type(target, WM::MOUSEMOVE);
        MSG msg{};
        msg.hwnd    = target;
        msg.message = WM::MOUSEMOVE;
        msg.wParam  = mk;
        msg.lParam  = ((static_cast<vitreo::u32>(winY) & 0xFFFF) << 16)
                  | (static_cast<vitreo::u32>(winX) & 0xFFFF);
        post_client_mouse_message(queue, msg.hwnd, msg.message,
                                  msg.wParam, msg.lParam);
    }
}

void CocoaBridge::wait_key_down(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    HWND target = keyboard_target(find_hwnd_for_window(win));
    if (target != NULL_HWND &&
        (!vtr_native_text_editor_focused(win) ||
         native_editor_key_to_guest((__bridge void*)win, ns_event))) {
        MSG msg{};
        msg.hwnd    = target;
        msg.wParam  = map_native_keycode_to_windows_vk([event keyCode]);
        msg.message = vtr_key_message(true, static_cast<u32>(msg.wParam), [event modifierFlags]);
        if (diag::input_diag()) {
            std::fprintf(stderr,
                "[input] keyDown(alt-pump) native=%u vk=0x%02llx mods=0x%llx\n",
                (unsigned)[event keyCode],
                (unsigned long long)msg.wParam,
                (unsigned long long)[event modifierFlags]);
        }
        if (msg.wParam != 0) {
            const bool was_down = native_key_is_down(
                static_cast<u32>(msg.wParam));
            msg.lParam = key_message_lparam(
                static_cast<u32>(msg.wParam), [event modifierFlags],
                true, was_down);
            note_native_key_transition(
                static_cast<u32>(msg.wParam), true,
                [event isARepeat]);
            msg.time = static_cast<u32>(continuous_tick_count_ms());
            queue.post_input(msg);
        }
    }
}

void CocoaBridge::wait_flags_changed(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    if (!win) win = [NSApp keyWindow];
    HWND target = keyboard_target(find_hwnd_for_window(win));
    if (target != NULL_HWND) {
        post_modifier_transitions(target, [event modifierFlags], queue);
    }
}

void CocoaBridge::wait_key_up(void* ns_event, MessageQueue& queue) {
    NSEvent* event = (__bridge NSEvent*)ns_event;
    NSWindow* win = [event window];
    HWND target = keyboard_target(find_hwnd_for_window(win));
    if (target != NULL_HWND &&
        (!vtr_native_text_editor_focused(win) ||
         native_editor_key_to_guest((__bridge void*)win, ns_event))) {
        MSG msg{};
        msg.hwnd    = target;
        msg.wParam  = map_native_keycode_to_windows_vk([event keyCode]);
        msg.message = vtr_key_message(false, static_cast<u32>(msg.wParam), [event modifierFlags]);
        if (msg.wParam != 0) {
            msg.lParam = key_message_lparam(
                static_cast<u32>(msg.wParam), [event modifierFlags],
                false, true);
            note_native_key_transition(static_cast<u32>(msg.wParam), false);
            msg.time = static_cast<u32>(continuous_tick_count_ms());
            queue.post_input(msg);
        }
    }
}

bool CocoaBridge::wait_events_impl(MessageQueue& queue, u32 timeout_ms,
                                   std::function<bool()> ready) {
    // The main thread waiting (e.g. for a SendMessage reply) still runs what
    // guest threads queued for it: the thread it waits for may be waiting on
    // exactly that.
    vtr_drain_main_work();
    // Same as pump_events: skip the sync roundtrip during live resize / teardown.
    if (m_in_live_resize.load(std::memory_order_relaxed) ||
        m_shutdown.load(std::memory_order_acquire) ||
        g_vtr_popup_menu_tracking.load(std::memory_order_acquire) > 0) {
        return false;
    }
    // nextEventMatchingMask before finishLaunching parks forever (no runloop
    // drain). Unit tests and headless bring-up that never created a window
    // must fall through to the MessageQueue CV wait instead.
    if (!m_app_launched) {
        return false;
    }
    // Set only once the block owns the dispatch scope, so a bailout from
    // vtr_run_on_main_sync_bailout (live resize or teardown arriving while
    // queued) also reports "did not wait".
    __block bool waited = false;
    vtr_run_on_main_sync_bailout(^{
        NativeEventDispatchScope dispatching;
        if (!dispatching.acquired) return;
        waited = true;
        ensure_app_initialized();

        // Cache queue pointer for delegate callbacks
        m_queue = &queue;

        wait_bind_queue(queue);

        @autoreleasepool {
            NSDate* untilDate = (timeout_ms == 0)
                ? [NSDate distantPast]
                : [NSDate dateWithTimeIntervalSinceNow:(static_cast<double>(timeout_ms) / 1000.0)];

            NSEvent* event = nil;
            {
                NativeEventWaitScope waiting;
                // Publish the active native wait before checking completion:
                // a reply is either observed here or posts an event below.
                if ((ready && ready()) || vtr_main_wake_pending()) return;
                event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                          untilDate:untilDate
                                             inMode:NSDefaultRunLoopMode
                                            dequeue:YES];
            }
            // A wake event ends the wait; there is nothing to dispatch.
            if (event != nil && vtr_consume_main_wake_event((__bridge void*)event)) {
                event = nil;
                // Same as the pump: the wake is not the worker's block.
                // Drain before this wait parks again.
                vtr_drain_main_work();
            }
            if (event != nil && vtr_perf_overlay_consume_key_event((__bridge void*)event)) {
                event = nil;
            }
            if (event) {
                [NSApp sendEvent:event];
                reassert_cursor_for_mouse_event((__bridge void*)event);

                wait_translate_event((__bridge void*)event, queue);
                pump_release_consumed_buttons((__bridge void*)event, queue, /*wait_path=*/true);
            }

            [NSApp updateWindows];
        }
    }, m_in_live_resize, &m_shutdown);

    // Drain remaining events without blocking.
    pump_events(queue);
    return waited;
}

} // namespace vitreo::windowing
