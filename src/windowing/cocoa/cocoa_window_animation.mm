// SPDX-License-Identifier: LGPL-2.1-only

/// @file cocoa_window_animation.mm
/// @brief AnimateWindow's show/hide effects on a top-level window's NSWindow.
///
/// user32's AnimateWindow (windows/window_tasks.cpp) keeps the Win32 contract
/// -- visibility, activation, the call's duration -- and asks the host for
/// the effect on the native window (shell verbs and window effects are
/// AppKit's). The four AnimateWindow effects map onto Core Animation on the
/// window's content:
///  * AW_BLEND: the NSWindow's alphaValue fades in or out;
///  * roll (no AW_SLIDE): a mask over the content grows from (show) or
///    shrinks toward (hide) the edge(s) the AW_HOR_* / AW_VER_* flags name;
///  * AW_SLIDE: the content moves in from, or out toward, those edges;
///  * AW_CENTER: the mask grows from, or collapses into, the centre.
/// The window's frame never changes, so the guest sees no WM_SIZE / WM_MOVE.
/// Window chrome AppKit draws (a native title bar) is not part of the
/// content and does not animate.

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "windowing/cocoa/objc_helpers.h"

#include <dispatch/dispatch.h>

namespace vitreo::windowing {

namespace {

constexpr u32 AW_HOR_POSITIVE = 0x00000001, AW_HOR_NEGATIVE = 0x00000002,
              AW_VER_POSITIVE = 0x00000004, AW_VER_NEGATIVE = 0x00000008,
              AW_CENTER = 0x00000010, AW_HIDE = 0x00010000, AW_BLEND = 0x00080000,
              AW_SLIDE = 0x00040000;

NSString* const kAnimationKey = @"vitreo.animatewindow";

/// The edge-anchored rectangle a roll starts from (show) or ends at (hide),
/// in the content layer's coordinates (origin bottom-left).
CGRect collapsed_rect(CGRect full, u32 flags) {
    CGRect r = full;
    if ((flags & AW_CENTER) != 0) {
        return CGRectMake(CGRectGetMidX(full), CGRectGetMidY(full), 0, 0);
    }
    const bool show = (flags & AW_HIDE) == 0;
    // Showing left-to-right starts at the left edge; hiding left-to-right
    // ends at the right edge (the window is wiped away in that direction).
    if ((flags & (AW_HOR_POSITIVE | AW_HOR_NEGATIVE)) != 0) {
        const bool at_left = ((flags & AW_HOR_POSITIVE) != 0) == show;
        r.origin.x = at_left ? CGRectGetMinX(full) : CGRectGetMaxX(full);
        r.size.width = 0;
    }
    if ((flags & (AW_VER_POSITIVE | AW_VER_NEGATIVE)) != 0) {
        // Top to bottom: shown from the top edge (maximum y in this space).
        const bool at_top = ((flags & AW_VER_POSITIVE) != 0) == show;
        r.origin.y = at_top ? CGRectGetMaxY(full) : CGRectGetMinY(full);
        r.size.height = 0;
    }
    return r;
}

/// The content offset a slide starts from (show) or ends at (hide).
CGPoint slide_offset(CGRect full, u32 flags) {
    const bool show = (flags & AW_HIDE) == 0;
    CGFloat dx = 0, dy = 0;
    if ((flags & AW_HOR_POSITIVE) != 0) dx = show ? -full.size.width : full.size.width;
    else if ((flags & AW_HOR_NEGATIVE) != 0) dx = show ? full.size.width : -full.size.width;
    // Top to bottom moves toward smaller y in a bottom-left origin space.
    if ((flags & AW_VER_POSITIVE) != 0) dy = show ? full.size.height : -full.size.height;
    else if ((flags & AW_VER_NEGATIVE) != 0) dy = show ? -full.size.height : full.size.height;
    return CGPointMake(dx, dy);
}

}  // namespace

bool CocoaBridge::prepare_window_animation(HWND hwnd, u32 flags) {
    __block bool ok = false;
    vtr_run_on_main_sync(^{
        auto it = m_windows.find(hwnd);
        if (it == m_windows.end() || it->second.ns_window == nullptr) return;
        NSWindow* win = reinterpret_cast<NSWindow*>(it->second.ns_window);
        NSView* content = [win contentView];
        if (content == nil) return;
        [content setWantsLayer:YES];
        CALayer* layer = [content layer];
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if ((flags & AW_BLEND) != 0) {
            if ((flags & AW_HIDE) == 0) [win setAlphaValue:0.0];
        } else if ((flags & AW_SLIDE) != 0 && (flags & AW_CENTER) == 0) {
            if ((flags & AW_HIDE) == 0) {
                const CGPoint off = slide_offset([layer bounds], flags);
                layer.transform = CATransform3DMakeTranslation(off.x, off.y, 0);
            }
        } else if ((flags & AW_HIDE) == 0) {
            CALayer* mask = [CALayer layer];
            mask.backgroundColor = [[NSColor blackColor] CGColor];
            mask.frame = collapsed_rect([layer bounds], flags);
            layer.mask = mask;
        }
        [CATransaction commit];
        ok = true;
    });
    return ok;
}

bool CocoaBridge::run_window_animation(HWND hwnd, u32 duration_ms, u32 flags) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block bool started = false;
    vtr_run_on_main_sync(^{
        auto it = m_windows.find(hwnd);
        if (it == m_windows.end() || it->second.ns_window == nullptr) return;
        NSWindow* win = reinterpret_cast<NSWindow*>(it->second.ns_window);
        NSView* content = [win contentView];
        if (content == nil) return;
        [content setWantsLayer:YES];
        CALayer* layer = [content layer];
        const CFTimeInterval seconds = duration_ms / 1000.0;
        const bool show = (flags & AW_HIDE) == 0;
        started = true;
        if ((flags & AW_BLEND) != 0) {
            [NSAnimationContext runAnimationGroup:^(NSAnimationContext* context) {
                context.duration = seconds;
                [[win animator] setAlphaValue:show ? 1.0 : 0.0];
            } completionHandler:^{
                dispatch_semaphore_signal(done);
            }];
            return;
        }
        [CATransaction begin];
        [CATransaction setAnimationDuration:seconds];
        [CATransaction setCompletionBlock:^{
            dispatch_semaphore_signal(done);
        }];
        if ((flags & AW_SLIDE) != 0 && (flags & AW_CENTER) == 0) {
            const CGPoint off = slide_offset([layer bounds], flags);
            CABasicAnimation* move = [CABasicAnimation animationWithKeyPath:@"transform"];
            move.fromValue = [NSValue valueWithCATransform3D:show ? CATransform3DMakeTranslation(off.x, off.y, 0)
                                                                  : CATransform3DIdentity];
            move.toValue = [NSValue valueWithCATransform3D:show ? CATransform3DIdentity
                                                                : CATransform3DMakeTranslation(off.x, off.y, 0)];
            move.duration = seconds;
            move.fillMode = kCAFillModeForwards;
            move.removedOnCompletion = NO;
            [CATransaction setDisableActions:YES];
            layer.transform = show ? CATransform3DIdentity : CATransform3DMakeTranslation(off.x, off.y, 0);
            [layer addAnimation:move forKey:kAnimationKey];
        } else {
            CALayer* mask = layer.mask;
            if (mask == nil) {
                mask = [CALayer layer];
                mask.backgroundColor = [[NSColor blackColor] CGColor];
                mask.frame = [layer bounds];
                layer.mask = mask;
            }
            const CGRect target = show ? [layer bounds] : collapsed_rect([layer bounds], flags);
            CABasicAnimation* grow = [CABasicAnimation animationWithKeyPath:@"bounds"];
            grow.fromValue = [NSValue valueWithRect:NSRectFromCGRect(mask.bounds)];
            grow.toValue = [NSValue valueWithRect:NSMakeRect(0, 0, target.size.width, target.size.height)];
            CABasicAnimation* place = [CABasicAnimation animationWithKeyPath:@"position"];
            place.fromValue = [NSValue valueWithPoint:NSPointFromCGPoint(mask.position)];
            const CGPoint center = CGPointMake(CGRectGetMidX(target), CGRectGetMidY(target));
            place.toValue = [NSValue valueWithPoint:NSPointFromCGPoint(center)];
            CAAnimationGroup* group = [CAAnimationGroup animation];
            group.animations = @[grow, place];
            group.duration = seconds;
            [CATransaction setDisableActions:YES];
            mask.bounds = CGRectMake(0, 0, target.size.width, target.size.height);
            mask.position = center;
            [mask addAnimation:group forKey:kAnimationKey];
        }
        [CATransaction commit];
    });
    if (!started) return false;
    // The call lasts the animation (AnimateWindow is synchronous); a stalled
    // main thread cannot hold the guest beyond the requested time and a
    // little more.
    (void)dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW,
                                                      static_cast<int64_t>(duration_ms + 250) * NSEC_PER_MSEC));
    return true;
}

void CocoaBridge::finish_window_animation(HWND hwnd) {
    vtr_run_on_main_sync(^{
        auto it = m_windows.find(hwnd);
        if (it == m_windows.end() || it->second.ns_window == nullptr) return;
        NSWindow* win = reinterpret_cast<NSWindow*>(it->second.ns_window);
        NSView* content = [win contentView];
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (content != nil && [content layer] != nil) {
            CALayer* layer = [content layer];
            [layer removeAnimationForKey:kAnimationKey];
            layer.transform = CATransform3DIdentity;
            layer.mask = nil;
        }
        [win setAlphaValue:1.0];
        [CATransaction commit];
    });
}

bool CocoaBridge::cancel_menu_tracking(HWND hwnd) {
    // EndMenu: the menu a window of the calling thread is tracking is the
    // menu bar AppKit shows for it; cancelTracking ends that menu's tracking
    // session, if any.
    if (hwnd != m_menu_target_hwnd) return false;
    vtr_run_on_main_async(^{
        NSMenu* bar = [NSApp mainMenu];
        if (bar == nil) return;
        [bar cancelTrackingWithoutAnimation];
        for (NSMenuItem* item in [bar itemArray]) {
            if ([item hasSubmenu]) [[item submenu] cancelTrackingWithoutAnimation];
        }
    });
    return true;
}

}  // namespace vitreo::windowing
