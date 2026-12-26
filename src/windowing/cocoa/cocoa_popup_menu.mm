// SPDX-License-Identifier: LGPL-2.1-only

/// @file cocoa_popup_menu.mm
/// @brief TrackPopupMenu's native presentation: an HMENU popup is an NSMenu
/// popped up at the Win32 point.
///
/// user32 (menus/popup_menu_track.cpp) owns the Win32 contract and runs the
/// menu loop on the calling guest thread; this file only builds NSMenus from
/// PopupMenuContent, places the menu by popup_menu_place (TPM_* alignment,
/// TPMPARAMS.rcExclude, screen edges) and reports what the user does on the
/// PopupMenuTracker. A submenu's items are asked for when AppKit is about to
/// show it (menuNeedsUpdate:), because the owner fills it in
/// WM_INITMENUPOPUP; while the guest thread answers, the main thread keeps
/// draining its own work queue so that thread's synchronous main-thread hops
/// cannot deadlock against it. Owner-drawn items are custom item views that
/// show the pixels the owner drew in WM_DRAWITEM.
///
/// Built without ARC, like the rest of windowing/cocoa.

#import <Cocoa/Cocoa.h>
#include "windowing/cocoa/objc_helpers.h"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "windowing/cocoa/cocoa_bridge_internal.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <unordered_map>
#include <vector>

NSImage* vtr_image_from_rgba(const std::vector<vitreo::u8>& rgba, vitreo::i32 cx, vitreo::i32 cy);

using vitreo::i32;
using vitreo::u32;
using vitreo::u8;
using vitreo::usize;
using vitreo::windowing::PopupMenuContent;
using vitreo::windowing::PopupMenuItem;
using vitreo::windowing::PopupMenuTracker;

/// An owner-drawn item: the owner's WM_DRAWITEM pixels, unselected and
/// selected, at the item's measured height and the menu's width.
@interface VtrOwnerDrawMenuView : NSView
@property(nonatomic, retain) NSImage* normalImage;
@property(nonatomic, retain) NSImage* selectedImage;
@end

@implementation VtrOwnerDrawMenuView
- (void)dealloc {
    [_normalImage release];
    [_selectedImage release];
    [super dealloc];
}
- (BOOL)isFlipped { return YES; }
- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    NSMenuItem* item = [self enclosingMenuItem];
    NSImage* image = ([item isHighlighted] && _selectedImage) ? _selectedImage : _normalImage;
    if (image) {
        [image drawInRect:NSMakeRect(0, 0, [image size].width, [image size].height)
                 fromRect:NSZeroRect
                operation:NSCompositingOperationSourceOver
                 fraction:1.0
           respectFlipped:YES
                    hints:nil];
    } else if ([item isHighlighted]) {
        [[NSColor selectedContentBackgroundColor] setFill];
        NSRectFill([self bounds]);
    }
}
- (void)mouseUp:(NSEvent*)event {
    (void)event;
    // An item with a custom view is not chosen by AppKit itself.
    NSMenuItem* item = [self enclosingMenuItem];
    NSMenu* menu = [item menu];
    if (item == nil || menu == nil || ![item isEnabled]) return;
    const NSInteger index = [menu indexOfItem:item];
    NSMenu* top = menu;
    while ([top supermenu]) top = [top supermenu];
    [top cancelTracking];
    [menu performActionForItemAtIndex:index];
}
@end

/// One TrackPopupMenu call on the main thread.
@interface VtrPopupMenuController : NSObject <NSMenuDelegate>
- (instancetype)initWithTracker:(std::shared_ptr<PopupMenuTracker>)tracker flags:(u32)flags;
- (NSMenu*)buildMenu:(const PopupMenuContent&)content;
- (void)fill:(NSMenu*)menu content:(const PopupMenuContent&)content;
- (void)run:(const vitreo::windowing::PopupMenuRequest&)request;
- (void)cancel;
- (void)applyImageUpdates;
@end

namespace vitreo::windowing {
std::atomic<int> g_vtr_popup_menu_tracking{0};
}

namespace {

/// Wait for the tracking thread's answer to @p ticket, servicing main-thread
/// work meanwhile (the guest thread may be inside a synchronous hop here).
PopupMenuContent wait_for_reply(PopupMenuTracker& tracker, vitreo::u64 ticket) {
    PopupMenuContent out;
    while (!tracker.wait_reply(ticket, out, std::chrono::milliseconds(5))) {
        vitreo::windowing::vtr_drain_main_work();
    }
    return out;
}

NSImage* stock_menu_image(u32 code) {
    // HBMMENU_* (winuser.h): 1 SYSTEM, 2 MBAR_RESTORE, 3 MBAR_MINIMIZE,
    // 5 MBAR_CLOSE, 6 MBAR_CLOSE_D, 7 MBAR_MINIMIZE_D, 8 POPUP_CLOSE,
    // 9 POPUP_RESTORE, 10 POPUP_MAXIMIZE, 11 POPUP_MINIMIZE. macOS artwork
    // stands for each (no Windows-derived pixels).
    if (code == 1) {
        NSImage* icon = [[[NSApp applicationIconImage] copy] autorelease];
        [icon setSize:NSMakeSize(16, 16)];
        return icon;
    }
    NSString* name = nil;
    switch (code) {
    case 2: case 9: name = @"rectangle.on.rectangle"; break;
    case 3: case 7: case 11: name = @"minus"; break;
    case 5: case 6: case 8: name = @"xmark"; break;
    case 10: name = @"rectangle"; break;
    default: return nil;
    }
    return [NSImage imageWithSystemSymbolName:name accessibilityDescription:nil];
}

/// "Ctrl+Shift+F5" -> key equivalent; false when the hint is no single key.
bool parse_accelerator(NSString* hint, NSString** key, NSEventModifierFlags* mods) {
    NSString* lower = [hint lowercaseString];
    NSArray<NSString*>* pieces = [lower componentsSeparatedByString:@"+"];
    NSString* last = [[pieces lastObject] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    NSEventModifierFlags m = 0;
    for (NSUInteger i = 0; i + 1 < [pieces count]; ++i) {
        NSString* p = [pieces[i] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if ([p isEqualToString:@"ctrl"]) m |= NSEventModifierFlagCommand;
        else if ([p isEqualToString:@"shift"]) m |= NSEventModifierFlagShift;
        else if ([p isEqualToString:@"alt"]) m |= NSEventModifierFlagOption;
        else return false;
    }
    if ([last length] == 1) {
        *key = last;
    } else if ([last hasPrefix:@"f"] && [last length] <= 3) {
        const NSInteger n = [[last substringFromIndex:1] integerValue];
        if (n < 1 || n > 24) return false;
        *key = [NSString stringWithFormat:@"%C", static_cast<unichar>(NSF1FunctionKey + n - 1)];
    } else if ([last isEqualToString:@"del"] || [last isEqualToString:@"delete"]) {
        *key = [NSString stringWithFormat:@"%C", static_cast<unichar>(NSDeleteFunctionKey)];
    } else {
        return false;
    }
    *mods = m;
    return true;
}

std::unordered_map<const PopupMenuTracker*, VtrPopupMenuController*>& controllers() {
    static auto* map = new std::unordered_map<const PopupMenuTracker*, VtrPopupMenuController*>();
    return *map;
}

}  // namespace

@implementation VtrPopupMenuController {
    std::shared_ptr<PopupMenuTracker> _tracker;
    u32 _flags;
    NSMenu* _root;
    // NSMenu* -> its HMENU, and for submenus the parent HMENU and position.
    std::unordered_map<void*, u32> _hmenu;
    std::unordered_map<void*, std::pair<u32, i32>> _parent;
    NSMutableArray* _menus;  // keeps every NSMenu alive for the session
    BOOL _acted;
    BOOL _ended;
}

- (instancetype)initWithTracker:(std::shared_ptr<PopupMenuTracker>)tracker flags:(u32)flags {
    if ((self = [super init])) {
        _tracker = std::move(tracker);
        _flags = flags;
        _menus = [[NSMutableArray alloc] init];
    }
    return self;
}

- (void)dealloc {
    [_menus release];
    [super dealloc];
}

- (NSMenu*)buildMenu:(const PopupMenuContent&)content {
    NSMenu* menu = [[[NSMenu alloc] initWithTitle:@""] autorelease];
    [menu setAutoenablesItems:NO];
    [menu setDelegate:self];
    if (_flags & 0x8000u) [menu setUserInterfaceLayoutDirection:NSUserInterfaceLayoutDirectionRightToLeft];
    [_menus addObject:menu];
    _hmenu[(void*)menu] = content.hmenu;
    [self fill:menu content:content];
    return menu;
}

- (void)fill:(NSMenu*)menu content:(const PopupMenuContent&)content {
    [menu removeAllItems];
    [menu setShowsStateColumn:!content.no_check];
    bool needs_render = false;
    for (usize i = 0; i < content.items.size(); ++i) {
        const PopupMenuItem& p = content.items[i];
        if (p.kind == PopupMenuItem::Kind::Separator) {
            [menu addItem:[NSMenuItem separatorItem]];
            continue;
        }
        NSString* label = vitreo::windowing::strip_win_accelerator(vitreo::windowing::to_nsstring(p.text));
        NSString* hint = nil;
        const NSRange tab = [label rangeOfString:@"\t"];
        if (tab.location != NSNotFound) {
            hint = [label substringFromIndex:tab.location + 1];
            label = [label substringToIndex:tab.location];
        }
        NSMenuItem* item = [[[NSMenuItem alloc] initWithTitle:(p.image_only ? @"" : label)
                                                       action:@selector(itemChosen:)
                                                keyEquivalent:@""] autorelease];
        [item setTarget:self];
        [item setTag:static_cast<NSInteger>(i)];
        if ([hint length] > 0) {
            NSString* key = nil;
            NSEventModifierFlags mods = 0;
            if (parse_accelerator(hint, &key, &mods)) {
                [item setKeyEquivalent:key];
                [item setKeyEquivalentModifierMask:mods];
            } else {
                [item setTitle:[NSString stringWithFormat:@"%@\t%@", label, hint]];
            }
        }
        if (p.is_default || p.right_order) {
            NSMutableDictionary* attrs = [NSMutableDictionary dictionary];
            NSFont* base = [NSFont menuFontOfSize:0];
            attrs[NSFontAttributeName] = p.is_default ? [NSFont boldSystemFontOfSize:[base pointSize]] : base;
            if (p.right_order) {
                NSMutableParagraphStyle* para = [[[NSMutableParagraphStyle alloc] init] autorelease];
                [para setBaseWritingDirection:NSWritingDirectionRightToLeft];
                attrs[NSParagraphStyleAttributeName] = para;
            }
            [item setAttributedTitle:[[[NSAttributedString alloc] initWithString:[item title]
                                                                      attributes:attrs] autorelease]];
        }
        [item setEnabled:!p.disabled];
        [item setState:p.checked ? NSControlStateValueOn : NSControlStateValueOff];
        if (p.checked && p.radio && p.check_on.empty()) {
            NSImage* dot = [NSImage imageWithSystemSymbolName:@"circle.fill" accessibilityDescription:nil];
            NSImageSymbolConfiguration* cfg = [NSImageSymbolConfiguration configurationWithPointSize:6
                                                                                              weight:NSFontWeightRegular];
            [item setOnStateImage:[dot imageWithSymbolConfiguration:cfg]];
        }
        if (!p.check_on.empty()) [item setOnStateImage:vtr_image_from_rgba(p.check_on, p.check_cx, p.check_cy)];
        if (!p.check_off.empty()) [item setOffStateImage:vtr_image_from_rgba(p.check_off, p.check_cx, p.check_cy)];
        if (p.owner_draw) {
            VtrOwnerDrawMenuView* view = [[[VtrOwnerDrawMenuView alloc]
                initWithFrame:NSMakeRect(0, 0, std::max(p.od_width, 1), std::max(p.od_height, 1))] autorelease];
            [view setAutoresizingMask:NSViewWidthSizable];
            [item setView:view];
            needs_render = true;
        } else if (!p.image.empty()) {
            [item setImage:vtr_image_from_rgba(p.image, p.image_cx, p.image_cy)];
        } else if (p.stock_image != 0) {
            [item setImage:stock_menu_image(p.stock_image)];
        } else if (p.image_cx > 0 && p.image_cy > 0) {
            needs_render = true;  // HBMMENU_CALLBACK: drawn below
        }
        if (p.kind == PopupMenuItem::Kind::Submenu) {
            NSMenu* sub = [[[NSMenu alloc] initWithTitle:label ? label : @""] autorelease];
            [sub setAutoenablesItems:NO];
            [sub setDelegate:self];
            [_menus addObject:sub];
            _hmenu[(void*)sub] = p.submenu;
            _parent[(void*)sub] = {content.hmenu, static_cast<i32>(i)};
            [item setAction:nil];
            [item setSubmenu:sub];
        }
        [menu addItem:item];
    }
    if (needs_render) {
        // WM_DRAWITEM at the menu's real width, in item order.
        PopupMenuTracker::Event e;
        e.kind = PopupMenuTracker::EventKind::RenderOwnerDraw;
        e.hmenu = content.hmenu;
        e.width = static_cast<i32>(std::lround([menu size].width));
        const PopupMenuContent drawn = wait_for_reply(*_tracker, _tracker->request(e));
        [self applyImages:drawn to:menu];
    }
}

- (void)applyImages:(const PopupMenuContent&)drawn to:(NSMenu*)menu {
    for (usize i = 0; i < drawn.items.size() && static_cast<NSInteger>(i) < [menu numberOfItems]; ++i) {
        const PopupMenuItem& p = drawn.items[i];
        if (p.image.empty() && p.image_selected.empty()) continue;
        NSMenuItem* item = [menu itemAtIndex:static_cast<NSInteger>(i)];
        if ([[item view] isKindOfClass:[VtrOwnerDrawMenuView class]]) {
            VtrOwnerDrawMenuView* view = (VtrOwnerDrawMenuView*)[item view];
            if (!p.image.empty()) [view setNormalImage:vtr_image_from_rgba(p.image, p.image_cx, p.image_cy)];
            if (!p.image_selected.empty()) {
                [view setSelectedImage:vtr_image_from_rgba(p.image_selected, p.image_cx, p.image_cy)];
            }
            [view setNeedsDisplay:YES];
        } else if (!p.image.empty()) {
            [item setImage:vtr_image_from_rgba(p.image, p.image_cx, p.image_cy)];
        }
    }
}

- (void)applyImageUpdates {
    for (auto& [hmenu, content] : _tracker->take_image_updates()) {
        for (NSMenu* menu in _menus) {
            auto it = _hmenu.find((void*)menu);
            if (it != _hmenu.end() && it->second == hmenu) [self applyImages:content to:menu];
        }
    }
}

- (void)post:(PopupMenuTracker::EventKind)kind menu:(NSMenu*)menu pos:(i32)pos {
    auto it = _hmenu.find((void*)menu);
    if (it == _hmenu.end()) return;
    PopupMenuTracker::Event e;
    e.kind = kind;
    e.hmenu = it->second;
    e.pos = pos;
    NSEvent* current = [NSApp currentEvent];
    const NSEventType type = current ? [current type] : NSEventTypeApplicationDefined;
    e.mouse = type == NSEventTypeMouseMoved || type == NSEventTypeLeftMouseDragged ||
              type == NSEventTypeRightMouseDragged || type == NSEventTypeLeftMouseUp ||
              type == NSEventTypeRightMouseUp || type == NSEventTypeLeftMouseDown ||
              type == NSEventTypeRightMouseDown;
    e.right_button = type == NSEventTypeRightMouseUp;
    _tracker->post(e);
}

// ---- NSMenuDelegate --------------------------------------------------------

- (BOOL)menuHasKeyEquivalent:(NSMenu*)menu forEvent:(NSEvent*)event target:(id*)target action:(SEL*)action {
    (void)menu; (void)event; (void)target; (void)action;
    return NO;  // no content requests for key-equivalent searches
}

- (void)menuNeedsUpdate:(NSMenu*)menu {
    auto parent = _parent.find((void*)menu);
    if (parent == _parent.end() || _ended) return;  // the root was filled up front
    PopupMenuTracker::Event e;
    e.kind = PopupMenuTracker::EventKind::OpenSubmenu;
    e.hmenu = _hmenu[(void*)menu];
    e.parent = parent->second.first;
    e.pos = parent->second.second;
    const PopupMenuContent content = wait_for_reply(*_tracker, _tracker->request(e));
    if (content.hmenu != 0) [self fill:menu content:content];
}

- (void)menuDidClose:(NSMenu*)menu {
    if (menu == _root) return;
    [self post:PopupMenuTracker::EventKind::CloseSubmenu menu:menu pos:-1];
}

- (void)menu:(NSMenu*)menu willHighlightItem:(NSMenuItem*)item {
    NSInteger index = item ? [menu indexOfItem:item] : -1;
    VITREO_TRACE("[popupmenu] host highlight index=%ld\n", static_cast<long>(index));
    for (NSMenuItem* other in [menu itemArray]) {
        if ([other view]) [[other view] setNeedsDisplay:YES];
    }
    [self post:PopupMenuTracker::EventKind::Highlight menu:menu pos:static_cast<i32>(index)];
}

- (void)itemChosen:(NSMenuItem*)item {
    VITREO_TRACE("[popupmenu] host chosen tag=%ld\n", static_cast<long>([item tag]));
    _acted = YES;
    NSMenu* menu = [item menu];
    [self post:PopupMenuTracker::EventKind::Choose menu:menu pos:static_cast<i32>([menu indexOfItem:item])];
}

// ---- session ---------------------------------------------------------------

- (void)finish {
    if (_ended) return;
    _ended = YES;
    PopupMenuTracker::Event e;
    e.kind = PopupMenuTracker::EventKind::Ended;
    _tracker->post(e);
    controllers().erase(_tracker.get());
    [self autorelease];
}

- (void)run:(const vitreo::windowing::PopupMenuRequest&)request {
    _root = [self buildMenu:request.root];
    if (_tracker->cancel_requested()) {
        [self finish];
        return;
    }
    // Placement in Win32 screen pixels (1 pixel = 1 point), on the monitor
    // holding the point; Win32 y runs down from the primary screen's top.
    const CGFloat flip = vtr_win32_flip_height();
    const NSSize size = [_root size];
    const i32 w = static_cast<i32>(std::lround(size.width));
    const i32 h = static_cast<i32>(std::lround(size.height));
    NSScreen* screen = [[NSScreen screens] firstObject];
    for (NSScreen* candidate in [NSScreen screens]) {
        const NSRect f = [candidate frame];
        const CGFloat wy = flip - request.y;
        if (request.x >= f.origin.x && request.x < NSMaxX(f) && wy > f.origin.y && wy <= NSMaxY(f)) {
            screen = candidate;
            break;
        }
    }
    const auto to_win = [&](NSRect r) {
        return vitreo::windowing::PopupMenuBounds{
            static_cast<i32>(r.origin.x), static_cast<i32>(flip - NSMaxY(r)),
            static_cast<i32>(NSMaxX(r)), static_cast<i32>(flip - r.origin.y)};
    };
    const auto monitor = to_win([screen frame]);
    const auto work = to_win([screen visibleFrame]);
    const bool in_work = request.x >= work.left && request.x < work.right && request.y >= work.top &&
                         request.y < work.bottom;
    const auto bounds = ((request.flags & 0x10000u) || in_work) ? work : monitor;
    vitreo::windowing::PopupMenuBounds exclude{request.exclude_left, request.exclude_top,
                                               request.exclude_right, request.exclude_bottom};
    const auto placed = vitreo::windowing::popup_menu_place(request.x, request.y, w, h, request.flags,
                                                            request.has_exclude ? &exclude : nullptr, bounds);
    const NSPoint location = NSMakePoint(placed.left, flip - placed.top);
    [self retain];  // until the session ends
    vitreo::windowing::g_vtr_popup_menu_tracking.fetch_add(1, std::memory_order_acq_rel);
    VITREO_TRACE("[popupmenu] host popUp at %.0f,%.0f size %dx%d\n", location.x, location.y, w, h);
    const BOOL chose = [_root popUpMenuPositioningItem:nil atLocation:location inView:nil];
    vitreo::windowing::g_vtr_popup_menu_tracking.fetch_sub(1, std::memory_order_acq_rel);
    VITREO_TRACE("[popupmenu] host popUp returned %d acted=%d\n", chose ? 1 : 0, _acted ? 1 : 0);
    if (chose && !_acted) {
        // The action reaches the target after tracking returns.
        CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{ [self finish]; });
        CFRunLoopWakeUp(CFRunLoopGetMain());
    } else {
        [self finish];
    }
    [self release];
}

- (void)cancel {
    [_root cancelTracking];
}

@end

namespace vitreo::windowing {

bool CocoaBridge::show_popup_menu(const PopupMenuRequest& request) {
    auto copy = std::make_shared<PopupMenuRequest>(request);
    dispatch_async(dispatch_get_main_queue(), ^{
        ensure_app_initialized();
        VtrPopupMenuController* controller =
            [[VtrPopupMenuController alloc] initWithTracker:copy->tracker flags:copy->flags];
        controllers()[copy->tracker.get()] = controller;
        // The controller releases itself when the session ends.
        [controller run:*copy];
    });
    return true;
}

void CocoaBridge::cancel_popup_menu(const std::shared_ptr<PopupMenuTracker>& tracker) {
    const PopupMenuTracker* key = tracker.get();
    vtr_run_on_main_async(^{
        auto it = controllers().find(key);
        if (it != controllers().end()) [it->second cancel];
    });
}

void CocoaBridge::refresh_popup_menu(const std::shared_ptr<PopupMenuTracker>& tracker) {
    const PopupMenuTracker* key = tracker.get();
    vtr_run_on_main_async(^{
        auto it = controllers().find(key);
        if (it != controllers().end()) [it->second applyImageUpdates];
    });
}

void CocoaBridge::popup_menu_key(const std::shared_ptr<PopupMenuTracker>& tracker, u32 vk) {
    // A keyboard message the guest's menu loop retrieved: the menu's input,
    // delivered as the key event AppKit's menu tracking reads.
    unichar ch = 0;
    unsigned short code = 0;
    switch (vk) {
    case 0x26: ch = NSUpArrowFunctionKey; code = 126; break;
    case 0x28: ch = NSDownArrowFunctionKey; code = 125; break;
    case 0x25: ch = NSLeftArrowFunctionKey; code = 123; break;
    case 0x27: ch = NSRightArrowFunctionKey; code = 124; break;
    case 0x0D: ch = '\r'; code = 36; break;
    case 0x1B: ch = 0x1B; code = 53; break;
    case 0x24: ch = NSHomeFunctionKey; code = 115; break;
    case 0x23: ch = NSEndFunctionKey; code = 119; break;
    case 0x20: ch = ' '; code = 49; break;
    default:
        if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) ch = static_cast<unichar>(vk >= 'A' ? vk + 32 : vk);
        break;
    }
    if (ch == 0) return;
    const PopupMenuTracker* key = tracker.get();
    vtr_run_on_main_async(^{
        if (controllers().find(key) == controllers().end()) return;
        NSString* s = [NSString stringWithCharacters:&ch length:1];
        NSEvent* event = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                          location:NSZeroPoint
                                     modifierFlags:0
                                         timestamp:[[NSProcessInfo processInfo] systemUptime]
                                      windowNumber:0
                                           context:nil
                                        characters:s
                       charactersIgnoringModifiers:s
                                         isARepeat:NO
                                           keyCode:code];
        [NSApp postEvent:event atStart:NO];
    });
}

}  // namespace vitreo::windowing
