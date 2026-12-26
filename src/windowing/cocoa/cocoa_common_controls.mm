/// @file cocoa_common_controls.mm
/// @brief Shared AppKit image helpers for the comctl32 controls whose state
/// user32 owns (straight RGBA <-> NSImage, SF Symbol glyphs, view snapshots
/// for WM_PRINTCLIENT). ToolbarWindow32 is painted by its user32 class
/// procedure (control_toolbar.cpp).
///
/// Manual reference counting (the windowing module is not ARC).

#import <Cocoa/Cocoa.h>
#include "windowing/cocoa/objc_helpers.h"
#include "windowing/cocoa/cocoa_bridge.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

using vitreo::i32;
using vitreo::u32;
using vitreo::u8;
using vitreo::usize;

NSImage* vtr_image_from_rgba(const std::vector<u8>& rgba, i32 cx, i32 cy) {
    if (cx <= 0 || cy <= 0 || rgba.size() < static_cast<usize>(cx) * cy * 4) return nil;
    NSBitmapImageRep* rep = [[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:nil pixelsWide:cx pixelsHigh:cy bitsPerSample:8 samplesPerPixel:4
        hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace
        bitmapFormat:NSBitmapFormatAlphaNonpremultiplied bytesPerRow:cx * 4 bitsPerPixel:32];
    if (!rep) return nil;
    std::copy(rgba.begin(), rgba.begin() + static_cast<std::ptrdiff_t>(cx) * cy * 4, rep.bitmapData);
    NSImage* image = [[[NSImage alloc] initWithSize:NSMakeSize(cx, cy)] autorelease];
    [image addRepresentation:rep];
    [rep release];
    return image;
}

namespace vitreo::windowing {
/// The NSImage the native controls build from image-list pixels (tests).
NSImage* vtr_image_from_rgba_for_tests(const std::vector<u8>& rgba, i32 cx, i32 cy) {
    return vtr_image_from_rgba(rgba, cx, cy);
}
} // namespace vitreo::windowing

/// Render @p image into a @p cx x @p cy straight-RGBA buffer, centered and
/// scaled to fit.
bool vtr_rgba_from_image(NSImage* image, i32 cx, i32 cy, std::vector<u8>& rgba, NSColor* tint) {
    if (!image || cx <= 0 || cy <= 0) return false;
    std::vector<u8> premul(static_cast<usize>(cx) * cy * 4, 0);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(premul.data(), cx, cy, 8, cx * 4, space,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    if (!ctx) return false;
    NSGraphicsContext* gc = [NSGraphicsContext graphicsContextWithCGContext:ctx flipped:NO];
    [NSGraphicsContext saveGraphicsState];
    [NSGraphicsContext setCurrentContext:gc];
    const NSSize size = image.size;
    const CGFloat scale = std::min(cx / std::max<CGFloat>(size.width, 1), cy / std::max<CGFloat>(size.height, 1));
    const CGFloat w = size.width * scale, h = size.height * scale;
    const NSRect dst = NSMakeRect((cx - w) / 2, (cy - h) / 2, w, h);
    [image drawInRect:dst fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
    if (tint) {
        [tint set];
        NSRectFillUsingOperation(NSMakeRect(0, 0, cx, cy), NSCompositingOperationSourceAtop);
    }
    [NSGraphicsContext restoreGraphicsState];
    CGContextRelease(ctx);
    rgba.assign(premul.size(), 0);
    for (usize i = 0; i < premul.size(); i += 4) {
        const u32 a = premul[i + 3];
        rgba[i + 3] = static_cast<u8>(a);
        for (int c = 0; c < 3; ++c)
            rgba[i + c] = a ? static_cast<u8>(std::min<u32>(255, (premul[i + c] * 255 + a / 2) / a)) : 0;
    }
    return true;
}

namespace vitreo::windowing {

bool CocoaBridge::render_symbol_rgba(const char* name, i32 cx, i32 cy, bool disabled,
                                     std::vector<u8>& rgba) {
    __block bool ok = false;
    __block std::vector<u8> out;
    NSString* symbol = [NSString stringWithUTF8String:name];
    vtr_run_on_main_sync(^{
        if (@available(macOS 11.0, *)) {
            NSImage* image = [NSImage imageWithSystemSymbolName:symbol accessibilityDescription:nil];
            if (!image) return;
            NSImageSymbolConfiguration* config =
                [NSImageSymbolConfiguration configurationWithPointSize:std::max(8, cy) * 0.72
                                                                weight:NSFontWeightRegular];
            image = [image imageWithSymbolConfiguration:config];
            ok = vtr_rgba_from_image(image, cx, cy, out,
                                     disabled ? [NSColor tertiaryLabelColor] : [NSColor secondaryLabelColor]);
        }
    });
    if (ok) rgba = std::move(out);
    return ok;
}

bool CocoaBridge::control_snapshot_rgba(HWND hwnd, i32& width, i32& height, std::vector<u8>& rgba) {
    __block bool ok = false;
    __block i32 w = 0, h = 0;
    __block std::vector<u8> out;
    vtr_run_on_main_sync(^{
        auto it = m_controls.find(hwnd);
        if (it == m_controls.end()) return;
        NSView* view = (__bridge NSView*)it->second;
        const NSRect b = view.bounds;
        w = static_cast<i32>(b.size.width); h = static_cast<i32>(b.size.height);
        if (w <= 0 || h <= 0) return;
        NSBitmapImageRep* rep = [[NSBitmapImageRep alloc]
            initWithBitmapDataPlanes:nil pixelsWide:w pixelsHigh:h bitsPerSample:8 samplesPerPixel:4
            hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace
            bitmapFormat:NSBitmapFormatAlphaNonpremultiplied bytesPerRow:w * 4 bitsPerPixel:32];
        if (!rep) return;
        std::fill(rep.bitmapData, rep.bitmapData + static_cast<usize>(w) * h * 4, 0);
        [view cacheDisplayInRect:b toBitmapImageRep:rep];
        out.assign(rep.bitmapData, rep.bitmapData + static_cast<usize>(w) * h * 4);
        [rep release];
        ok = true;
    });
    if (ok) { width = w; height = h; rgba = std::move(out); }
    return ok;
}

} // namespace vitreo::windowing

// =============================================================================
// List view (SysListView32) as an NSTableView
// =============================================================================

namespace {
using vitreo::windowing::CocoaBridge;
using ListViewEvent = CocoaBridge::ListViewEvent;
}

@class VtrListViewController;

@interface VtrListTableView : NSTableView
@property(nonatomic, assign) VtrListViewController* controller;
@end

@interface VtrListViewController : NSObject <NSTableViewDataSource, NSTableViewDelegate> {
@public
    vitreo::windowing::CocoaBridge* _bridge;
    vitreo::windowing::HWND _hwnd;
    CocoaBridge::ListViewStructure _structure;
    std::vector<CocoaBridge::ListViewRow> _rows;
    std::vector<bool> _have;
    NSMutableDictionary<NSNumber*, NSImage*>* _images;
    NSScrollView* _scroll;
    VtrListTableView* _table;
    BOOL _suppress;
    vitreo::i32 _requestedFirst, _requestedLast;
}
- (void)push:(ListViewEvent)event;
- (NSPoint)clientPoint:(NSEvent*)event;
@end

static vitreo::u32 vtr_vk_for_event(NSEvent* event) {
    switch (event.keyCode) {
        case 36: case 76: return 0x0D;  // Return / keypad Enter
        case 51: return 0x08;           // Backspace
        case 117: return 0x2E;          // Forward delete
        case 53: return 0x1B;           // Escape
        case 48: return 0x09;           // Tab
        case 123: return 0x25; case 126: return 0x26; case 124: return 0x27; case 125: return 0x28;
        case 115: return 0x24; case 119: return 0x23; case 116: return 0x21; case 121: return 0x22;
        case 122: return 0x70; case 120: return 0x71; case 99: return 0x72; case 118: return 0x73;
        case 96: return 0x74; case 97: return 0x75; case 98: return 0x76; case 100: return 0x77;
        case 101: return 0x78; case 109: return 0x79; case 103: return 0x7A; case 111: return 0x7B;
        default: break;
    }
    NSString* c = event.charactersIgnoringModifiers.uppercaseString;
    if (c.length == 1) {
        const unichar ch = [c characterAtIndex:0];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) return ch;
        if (ch == ' ') return 0x20;
    }
    return 0;
}

static vitreo::u32 vtr_modifiers(NSEvent* event) {
    const NSEventModifierFlags f = event.modifierFlags;
    return ((f & NSEventModifierFlagShift) ? 1u : 0u) | ((f & NSEventModifierFlagControl) ? 2u : 0u) |
           ((f & NSEventModifierFlagOption) ? 4u : 0u);
}

@implementation VtrListTableView
- (void)keyDown:(NSEvent*)event {
    const vitreo::u32 vk = vtr_vk_for_event(event);
    if (vk != 0) {
        ListViewEvent e;
        e.kind = ListViewEvent::Key;
        e.vk = vk;
        e.modifiers = vtr_modifiers(event);
        [_controller push:e];
    }
    // Navigation stays AppKit's (the selection change is reported).
    if (vk >= 0x21 && vk <= 0x28) { [super keyDown:event]; return; }
    if (vk == 0 && event.characters.length) [super keyDown:event];  // type-select
}
- (NSMenu*)menuForEvent:(NSEvent*)event {
    // Windows selects the item under a right click, then the owner gets
    // NM_RCLICK (and WM_CONTEXTMENU).
    const NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
    const NSInteger row = [self rowAtPoint:p];
    if (row >= 0 && ![self isRowSelected:row])
        [self selectRowIndexes:[NSIndexSet indexSetWithIndex:static_cast<NSUInteger>(row)] byExtendingSelection:NO];
    ListViewEvent e;
    e.kind = ListViewEvent::RightClick;
    e.row = static_cast<vitreo::i32>(row);
    e.column = static_cast<vitreo::i32>([self columnAtPoint:p]);
    const NSPoint c = [_controller clientPoint:event];
    e.x = static_cast<vitreo::i32>(c.x); e.y = static_cast<vitreo::i32>(c.y);
    e.modifiers = vtr_modifiers(event);
    [_controller push:e];
    return nil;
}
- (BOOL)becomeFirstResponder {
    const BOOL ok = [super becomeFirstResponder];
    if (ok) { ListViewEvent e; e.kind = ListViewEvent::FocusIn; [_controller push:e]; }
    return ok;
}
- (BOOL)resignFirstResponder {
    const BOOL ok = [super resignFirstResponder];
    if (ok) { ListViewEvent e; e.kind = ListViewEvent::FocusOut; [_controller push:e]; }
    return ok;
}
@end

@implementation VtrListViewController
- (void)dealloc {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [_images release];
    [super dealloc];
}
- (void)push:(ListViewEvent)event {
    if (_bridge) _bridge->listview_push_event(_hwnd, std::move(event));
}
- (NSPoint)clientPoint:(NSEvent*)event {
    const NSPoint p = [_scroll convertPoint:event.locationInWindow fromView:nil];
    return NSMakePoint(p.x, _scroll.isFlipped ? p.y : _scroll.bounds.size.height - p.y);
}
- (NSInteger)numberOfRowsInTableView:(NSTableView*)tableView {
    (void)tableView;
    return _structure.count;
}
- (void)requestRow:(vitreo::i32)row {
    const NSRange visible = [_table rowsInRect:_table.visibleRect];
    const vitreo::i32 first = static_cast<vitreo::i32>(visible.location);
    const vitreo::i32 last = static_cast<vitreo::i32>(visible.location + std::max<NSUInteger>(visible.length, 1) - 1);
    if (row >= _requestedFirst && row <= _requestedLast) return;
    _requestedFirst = first;
    _requestedLast = std::max(last, row);
    ListViewEvent e;
    e.kind = ListViewEvent::NeedRows;
    e.first = first;
    e.last = _requestedLast;
    [self push:e];
}
- (NSView*)tableView:(NSTableView*)tableView viewForTableColumn:(NSTableColumn*)column row:(NSInteger)row {
    const vitreo::i32 col = static_cast<vitreo::i32>([tableView.tableColumns indexOfObject:column]);
    NSTableCellView* cell = [tableView makeViewWithIdentifier:@"vtrcell" owner:self];
    if (!cell) {
        cell = [[[NSTableCellView alloc] initWithFrame:NSMakeRect(0, 0, 100, _structure.row_height)] autorelease];
        cell.identifier = @"vtrcell";
        NSImageView* iv = [[[NSImageView alloc] initWithFrame:NSZeroRect] autorelease];
        iv.imageScaling = NSImageScaleProportionallyDown;
        NSTextField* tf = [NSTextField labelWithString:@""];
        tf.lineBreakMode = NSLineBreakByTruncatingTail;
        tf.font = [NSFont systemFontOfSize:11];
        [cell addSubview:iv];
        [cell addSubview:tf];
        cell.imageView = iv;
        cell.textField = tf;
    }
    const bool have = row >= 0 && static_cast<vitreo::usize>(row) < _have.size() && _have[row];
    if (!have) [self requestRow:static_cast<vitreo::i32>(row)];
    const CocoaBridge::ListViewRow* r = have ? &_rows[row] : nullptr;
    NSString* text = @"";
    if (r && col >= 0 && static_cast<vitreo::usize>(col) < r->texts.size()) {
        const auto& t = r->texts[col];
        text = [NSString stringWithCharacters:reinterpret_cast<const unichar*>(t.data()) length:t.size()];
    }
    cell.textField.stringValue = text;
    const vitreo::u32 fmt = col >= 0 && static_cast<vitreo::usize>(col) < _structure.columns.size() ? _structure.columns[col].fmt : 0;
    cell.textField.alignment = (fmt & 3) == 1 ? NSTextAlignmentRight : ((fmt & 3) == 2 ? NSTextAlignmentCenter : NSTextAlignmentLeft);
    NSImage* image = nil;
    if (col == 0 && r && r->image >= 0) image = _images[@(r->image)];
    cell.imageView.image = image;
    cell.textField.textColor = (r && (r->state & 0x4)) ? [NSColor secondaryLabelColor] : [NSColor labelColor];  // LVIS_CUT
    const CGFloat h = _structure.row_height;
    const CGFloat icon = col == 0 ? std::max(_structure.image_cx, 16) : 0;
    const CGFloat w = column.width;
    cell.imageView.frame = col == 0 ? NSMakeRect(2, (h - _structure.image_cy) / 2, icon, _structure.image_cy) : NSZeroRect;
    const NSSize ts = [cell.textField sizeThatFits:NSMakeSize(10000, h)];
    const CGFloat tx = col == 0 ? icon + 6 : 2;
    cell.textField.frame = NSMakeRect(tx, std::round((h - ts.height) / 2), std::max<CGFloat>(0, w - tx - 2), ts.height);
    return cell;
}
- (void)tableViewSelectionDidChange:(NSNotification*)note {
    (void)note;
    if (_suppress) return;
    ListViewEvent e;
    e.kind = ListViewEvent::Selection;
    NSIndexSet* set = _table.selectedRowIndexes;
    for (NSUInteger idx = set.firstIndex; idx != NSNotFound; idx = [set indexGreaterThanIndex:idx])
        e.selection.push_back(static_cast<vitreo::i32>(idx));
    e.focus = static_cast<vitreo::i32>(_table.selectedRow);
    [self push:e];
}
- (void)tableView:(NSTableView*)tableView didClickTableColumn:(NSTableColumn*)column {
    ListViewEvent e;
    e.kind = ListViewEvent::ColumnClick;
    e.column = static_cast<vitreo::i32>([tableView.tableColumns indexOfObject:column]);
    [self push:e];
}
- (void)tableViewColumnDidResize:(NSNotification*)note {
    if (_suppress) return;
    NSTableColumn* column = note.userInfo[@"NSTableColumn"];
    if (!column) return;
    ListViewEvent e;
    e.kind = ListViewEvent::ColumnResized;
    e.column = static_cast<vitreo::i32>([_table.tableColumns indexOfObject:column]);
    e.width = static_cast<vitreo::i32>(column.width);
    [self push:e];
}
- (void)clicked:(id)sender {
    (void)sender;
    NSEvent* ev = [NSApp currentEvent];
    ListViewEvent e;
    e.kind = ListViewEvent::Click;
    e.row = static_cast<vitreo::i32>(_table.clickedRow);
    e.column = static_cast<vitreo::i32>(_table.clickedColumn);
    if (ev) { const NSPoint c = [self clientPoint:ev]; e.x = static_cast<vitreo::i32>(c.x); e.y = static_cast<vitreo::i32>(c.y); e.modifiers = vtr_modifiers(ev); }
    if (e.row < 0 && _table.clickedColumn < 0) return;
    [self push:e];
}
- (void)doubleClicked:(id)sender {
    (void)sender;
    NSEvent* ev = [NSApp currentEvent];
    ListViewEvent e;
    e.kind = ListViewEvent::DoubleClick;
    e.row = static_cast<vitreo::i32>(_table.clickedRow);
    e.column = static_cast<vitreo::i32>(_table.clickedColumn);
    if (ev) { const NSPoint c = [self clientPoint:ev]; e.x = static_cast<vitreo::i32>(c.x); e.y = static_cast<vitreo::i32>(c.y); e.modifiers = vtr_modifiers(ev); }
    [self push:e];
}
- (void)scrolled:(NSNotification*)note {
    (void)note;
    const NSRange visible = [_table rowsInRect:_table.visibleRect];
    ListViewEvent e;
    e.kind = ListViewEvent::Scrolled;
    e.first = static_cast<vitreo::i32>(visible.location);
    e.last = static_cast<vitreo::i32>(visible.location + visible.length) - 1;
    [self push:e];
}
@end

namespace vitreo::windowing {
NSView* vtr_make_listview(vitreo::windowing::CocoaBridge* bridge, vitreo::windowing::HWND hwnd, NSRect frame,
                          void** controller_out) {
    NSScrollView* scroll = [[NSScrollView alloc] initWithFrame:frame];
    scroll.hasVerticalScroller = YES;
    scroll.hasHorizontalScroller = YES;
    scroll.autohidesScrollers = YES;
    scroll.borderType = NSBezelBorder;
    VtrListTableView* table = [[VtrListTableView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
    VtrListViewController* c = [[VtrListViewController alloc] init];
    c->_bridge = bridge;
    c->_hwnd = hwnd;
    c->_images = [[NSMutableDictionary alloc] init];
    c->_scroll = scroll;
    c->_table = table;
    c->_requestedFirst = 0;
    c->_requestedLast = -1;
    table.controller = c;
    table.dataSource = c;
    table.delegate = c;
    table.allowsMultipleSelection = YES;
    table.allowsEmptySelection = YES;
    table.allowsColumnReordering = NO;
    table.usesAlternatingRowBackgroundColors = NO;
    table.columnAutoresizingStyle = NSTableViewNoColumnAutoresizing;
    if (@available(macOS 11.0, *)) table.style = NSTableViewStylePlain;
    table.intercellSpacing = NSMakeSize(0, 0);
    table.target = c;
    table.action = @selector(clicked:);
    table.doubleAction = @selector(doubleClicked:);
    NSTableColumn* col = [[[NSTableColumn alloc] initWithIdentifier:@"c0"] autorelease];
    col.width = frame.size.width;
    [table addTableColumn:col];
    scroll.documentView = table;
    scroll.contentView.postsBoundsChangedNotifications = YES;
    [[NSNotificationCenter defaultCenter] addObserver:c selector:@selector(scrolled:)
                                                 name:NSViewBoundsDidChangeNotification object:scroll.contentView];
    [table release];
    *controller_out = (__bridge void*)c;  // retained by the bridge's map
    return scroll;
}
} // namespace vitreo::windowing

namespace vitreo::windowing {

void CocoaBridge::listview_push_event(HWND hwnd, ListViewEvent event) {
    bool wake = false;
    {
        std::lock_guard lock(m_listview_event_mutex);
        auto& q = m_listview_events[hwnd];
        // Coalesce repeated visibility reports.
        if ((event.kind == ListViewEvent::Scrolled || event.kind == ListViewEvent::NeedRows) && !q.empty() &&
            q.back().kind == event.kind)
            q.back() = std::move(event);
        else
            q.push_back(std::move(event));
        wake = q.size() == 1;
    }
    if (wake && m_listview_wake) m_listview_wake(hwnd);
}

bool CocoaBridge::listview_take_events(HWND hwnd, std::vector<ListViewEvent>& out) {
    std::lock_guard lock(m_listview_event_mutex);
    auto it = m_listview_events.find(hwnd);
    if (it == m_listview_events.end() || it->second.empty()) return false;
    out = std::move(it->second);
    it->second.clear();
    return true;
}

static VtrListViewController* vtr_listview(std::unordered_map<HWND, void*>& map, HWND hwnd) {
    auto it = map.find(hwnd);
    return it == map.end() ? nil : (__bridge VtrListViewController*)it->second;
}

void CocoaBridge::listview_set_structure(HWND hwnd, const ListViewStructure& structure) {
    if (!m_controls.contains(hwnd)) return;  // no native view (yet)
    ListViewStructure copy = structure;
    vtr_run_on_main_sync(^{
        VtrListViewController* c = vtr_listview(m_listviews, hwnd);
        if (!c) return;
        c->_suppress = YES;
        const bool columns_changed = c->_structure.columns.size() != copy.columns.size() ||
            !std::equal(copy.columns.begin(), copy.columns.end(), c->_structure.columns.begin(),
                        [](const ListViewColumnView& a, const ListViewColumnView& b) {
                            return a.text == b.text && a.width == b.width && a.fmt == b.fmt && a.subitem == b.subitem;
                        });
        const bool count_changed = c->_structure.count != copy.count;
        c->_structure = copy;
        NSTableView* t = c->_table;
        if (columns_changed) {
            while (t.tableColumns.count) [t removeTableColumn:t.tableColumns.lastObject];
            for (usize i = 0; i < copy.columns.size(); ++i) {
                NSTableColumn* col = [[[NSTableColumn alloc] initWithIdentifier:[NSString stringWithFormat:@"c%zu", i]] autorelease];
                const auto& cv = copy.columns[i];
                col.title = [NSString stringWithCharacters:reinterpret_cast<const unichar*>(cv.text.data()) length:cv.text.size()];
                col.width = std::max(cv.width, 0);
                col.minWidth = 0;
                col.resizingMask = NSTableColumnUserResizingMask;
                col.headerCell.alignment = (cv.fmt & 3) == 1 ? NSTextAlignmentRight : ((cv.fmt & 3) == 2 ? NSTextAlignmentCenter : NSTextAlignmentLeft);
                [t addTableColumn:col];
            }
        }
        // LVS_NOCOLUMNHEADER / a non-report view: no header row at all. The
        // scroll view keeps the header's clip view until it re-tiles.
        const bool had_header = t.headerView != nil;
        if (!copy.header) t.headerView = nil;
        else if (!t.headerView) t.headerView = [[[NSTableHeaderView alloc] init] autorelease];
        if (had_header != (t.headerView != nil)) [c->_scroll tile];
        t.allowsMultipleSelection = copy.single_select ? NO : YES;
        t.gridStyleMask = copy.grid ? (NSTableViewSolidVerticalGridLineMask | NSTableViewSolidHorizontalGridLineMask)
                                    : NSTableViewGridNone;
        t.rowHeight = std::max(copy.row_height, 16) - t.intercellSpacing.height;
        if (count_changed || columns_changed) {
            c->_rows.assign(static_cast<usize>(std::max(copy.count, 0)), {});
            c->_have.assign(static_cast<usize>(std::max(copy.count, 0)), false);
            c->_requestedFirst = 0;
            c->_requestedLast = -1;
            [t reloadData];
        }
        c->_suppress = NO;
    });
}

void CocoaBridge::listview_set_rows(HWND hwnd, i32 first, std::vector<ListViewRow> rows) {
    if (!m_controls.contains(hwnd)) return;  // no native view (yet)
    __block std::vector<ListViewRow> copy = std::move(rows);
    vtr_run_on_main_sync(^{
        VtrListViewController* c = vtr_listview(m_listviews, hwnd);
        if (!c || first < 0) return;
        c->_suppress = YES;
        NSMutableIndexSet* changed = [NSMutableIndexSet indexSet];
        NSMutableIndexSet* selected = [NSMutableIndexSet indexSet];
        bool selection_known = true;
        for (usize k = 0; k < copy.size(); ++k) {
            const usize i = static_cast<usize>(first) + k;
            if (i >= c->_rows.size()) break;
            c->_rows[i] = std::move(copy[k]);
            c->_have[i] = true;
            [changed addIndex:i];
        }
        (void)selected; (void)selection_known;
        c->_requestedFirst = 0;
        c->_requestedLast = -1;
        if (changed.count) {
            NSIndexSet* cols = [NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, c->_table.numberOfColumns)];
            [c->_table reloadDataForRowIndexes:changed columnIndexes:cols];
        }
        c->_suppress = NO;
    });
}

void CocoaBridge::listview_set_images(HWND hwnd, std::vector<std::pair<i32, ListViewImage>> images, bool reset) {
    if (!m_controls.contains(hwnd)) return;  // no native view (yet)
    __block std::vector<std::pair<i32, ListViewImage>> copy = std::move(images);
    vtr_run_on_main_sync(^{
        VtrListViewController* c = vtr_listview(m_listviews, hwnd);
        if (!c) return;
        if (reset) [c->_images removeAllObjects];
        for (auto& [index, image] : copy) {
            NSImage* ns = vtr_image_from_rgba(image.rgba, image.cx, image.cy);
            if (ns) c->_images[@(index)] = ns;
        }
        [c->_table reloadData];
    });
}

void CocoaBridge::listview_set_selection(HWND hwnd, const std::vector<i32>& selected, i32 focus) {
    if (!m_controls.contains(hwnd)) return;  // no native view (yet)
    std::vector<i32> copy = selected;
    vtr_run_on_main_sync(^{
        VtrListViewController* c = vtr_listview(m_listviews, hwnd);
        if (!c) return;
        c->_suppress = YES;
        NSMutableIndexSet* set = [NSMutableIndexSet indexSet];
        for (i32 i : copy) if (i >= 0 && i < c->_structure.count) [set addIndex:static_cast<NSUInteger>(i)];
        [c->_table selectRowIndexes:set byExtendingSelection:NO];
        (void)focus;
        c->_suppress = NO;
    });
}

void CocoaBridge::listview_ensure_visible(HWND hwnd, i32 row) {
    if (!m_controls.contains(hwnd)) return;  // no native view (yet)
    vtr_run_on_main_sync(^{
        VtrListViewController* c = vtr_listview(m_listviews, hwnd);
        if (!c || row < 0 || row >= c->_structure.count) return;
        [c->_table scrollRowToVisible:row];
    });
}

} // namespace vitreo::windowing

// =============================================================================
// Host icons for the shell's system image list
// =============================================================================

#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

namespace vitreo::windowing {

bool CocoaBridge::host_icon_rgba(HostIconKind kind, const std::string& extension, i32 px,
                                 std::vector<u8>& rgba) {
    __block bool ok = false;
    __block std::vector<u8> out;
    NSString* ext = [NSString stringWithUTF8String:extension.c_str()];
    vtr_run_on_main_sync(^{
        @autoreleasepool {
            NSWorkspace* ws = [NSWorkspace sharedWorkspace];
            UTType* type = nil;
            switch (kind) {
                case HostIconKind::Folder:
                case HostIconKind::OpenFolder: type = UTTypeFolder; break;
                case HostIconKind::Drive: type = UTTypeVolume; break;
                case HostIconKind::Executable: type = UTTypeExecutable; break;
                case HostIconKind::Document: type = UTTypeData; break;
                case HostIconKind::Extension:
                    type = ext.length ? [UTType typeWithFilenameExtension:ext] : nil;
                    if (!type) type = UTTypeData;
                    break;
                case HostIconKind::AliasBadge: break;
            }
            NSImage* icon = nil;
            if (kind == HostIconKind::AliasBadge) {
                // IconServices' alias badge ('abdg', kAliasBadgeIcon): the
                // arrow Finder draws on aliases, bottom-left of the canvas.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                icon = [ws iconForFileType:NSFileTypeForHFSTypeCode('abdg')];
#pragma clang diagnostic pop
            } else {
                icon = [ws iconForContentType:type];
            }
            if (!icon) return;
            NSImage* sized = [[icon copy] autorelease];
            sized.size = NSMakeSize(px, px);
            if (kind == HostIconKind::AliasBadge) {
                // The shell's link overlay covers the bottom-left 13/32 of
                // the icon (shgfi_overlay_probe: overlay pixels 0..13 x
                // 19..32 at 32 px, 0..6 x 9..16 at 16 px); the host badge is
                // drawn into that square on a transparent canvas.
                const CGFloat side = std::round(px * 13.0 / 32.0);
                NSImage* canvas = [[[NSImage alloc] initWithSize:NSMakeSize(px, px)] autorelease];
                [canvas lockFocus];
                [icon drawInRect:NSMakeRect(0, 0, side, side) fromRect:NSZeroRect
                       operation:NSCompositingOperationSourceOver fraction:1.0];
                [canvas unlockFocus];
                sized = canvas;
            }
            ok = vtr_rgba_from_image(sized, px, px, out, nil);
        }
    });
    if (ok) rgba = std::move(out);
    return ok;
}

} // namespace vitreo::windowing

// =============================================================================
// ComboBoxEx32: image + edit field + drop-down menu
// =============================================================================

namespace {
using ComboExEvent = vitreo::windowing::CocoaBridge::ComboExEvent;
}

@interface VtrComboExView : NSView <NSTextFieldDelegate> {
@public
    vitreo::windowing::CocoaBridge* _bridge;
    vitreo::windowing::HWND _hwnd;
    NSImageView* _image;
    NSTextField* _field;
    NSButton* _arrow;
    BOOL _suppress;
    BOOL _changed;
}
@end

static std::u16string vtr_u16(NSString* s) {
    std::u16string out(s.length, u'\0');
    [s getCharacters:reinterpret_cast<unichar*>(out.data()) range:NSMakeRange(0, s.length)];
    return out;
}

@implementation VtrComboExView
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)becomeFirstResponder {
    // The control's keyboard focus is its edit field (SetFocus on the
    // ComboBoxEx lands in its edit on Windows).
    if (_field.editable && self.window) {
        NSTextField* field = _field;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (field.window && field.currentEditor == nil) [field.window makeFirstResponder:field];
        });
    }
    return YES;
}
- (void)push:(ComboExEvent)e { if (_bridge) _bridge->comboex_push_event(_hwnd, std::move(e)); }
- (void)arrowClicked:(id)sender {
    (void)sender;
    if (_changed) {
        ComboExEvent end; end.kind = ComboExEvent::EndEdit; end.why = 4; end.text = vtr_u16(_field.stringValue);
        [self push:end];
        _changed = NO;
    }
    ComboExEvent e; e.kind = ComboExEvent::DropDown; [self push:e];
}
- (void)controlTextDidBeginEditing:(NSNotification*)note {
    (void)note;
    ComboExEvent e; e.kind = ComboExEvent::BeginEdit; [self push:e];
}
- (void)controlTextDidChange:(NSNotification*)note {
    (void)note;
    if (_suppress) return;
    _changed = YES;
    ComboExEvent e; e.kind = ComboExEvent::EditChange; e.text = vtr_u16(_field.stringValue); [self push:e];
}
- (BOOL)control:(NSControl*)control textView:(NSTextView*)textView doCommandBySelector:(SEL)sel {
    (void)control; (void)textView;
    if (sel == @selector(insertNewline:) || sel == @selector(cancelOperation:)) {
        ComboExEvent e; e.kind = ComboExEvent::EndEdit; e.why = sel == @selector(insertNewline:) ? 2u : 3u;
        e.text = vtr_u16(_field.stringValue);
        [self push:e];
        _changed = NO;
        return YES;
    }
    if (sel == @selector(moveDown:) && ([NSApp currentEvent].modifierFlags & NSEventModifierFlagOption)) {
        [self arrowClicked:nil];
        return YES;
    }
    return NO;
}
- (void)controlTextDidEndEditing:(NSNotification*)note {
    (void)note;
    if (!_changed) return;
    _changed = NO;
    ComboExEvent e; e.kind = ComboExEvent::EndEdit; e.why = 1; e.text = vtr_u16(_field.stringValue);
    [self push:e];
}
- (void)vtrSetText:(NSString*)text {
    _suppress = YES;
    if (![_field.stringValue isEqualToString:text]) _field.stringValue = text;
    _suppress = NO;
}
- (void)menuChose:(NSMenuItem*)item {
    ComboExEvent e; e.kind = ComboExEvent::Select; e.index = static_cast<vitreo::i32>(item.tag); [self push:e];
}
@end

namespace vitreo::windowing {

NSView* vtr_make_comboex(CocoaBridge* bridge, HWND hwnd, NSRect frame, bool editable) {
    frame.size.height = 23;
    VtrComboExView* v = [[VtrComboExView alloc] initWithFrame:frame];
    v->_bridge = bridge;
    v->_hwnd = hwnd;
    const CGFloat w = frame.size.width, h = frame.size.height;
    v->_image = [[[NSImageView alloc] initWithFrame:NSMakeRect(3, (h - 16) / 2, 16, 16)] autorelease];
    v->_field = [[[NSTextField alloc] initWithFrame:NSMakeRect(22, 1, std::max<CGFloat>(0, w - 22 - 20), h - 2)] autorelease];
    v->_field.editable = editable ? YES : NO;
    v->_field.selectable = YES;
    v->_field.bezeled = NO;
    v->_field.drawsBackground = NO;
    v->_field.font = [NSFont systemFontOfSize:12];
    v->_field.lineBreakMode = NSLineBreakByTruncatingHead;
    v->_field.delegate = v;
    v->_field.autoresizingMask = NSViewWidthSizable;
    if (@available(macOS 11.0, *)) {
        v->_arrow = [NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:@"chevron.down" accessibilityDescription:nil]
                                       target:v action:@selector(arrowClicked:)];
    } else {
        v->_arrow = [NSButton buttonWithTitle:@"v" target:v action:@selector(arrowClicked:)];
    }
    v->_arrow.bordered = NO;
    v->_arrow.frame = NSMakeRect(w - 20, 0, 20, h);
    v->_arrow.autoresizingMask = NSViewMinXMargin;
    v.wantsLayer = YES;
    v.layer.borderWidth = 1;
    v.layer.borderColor = [NSColor separatorColor].CGColor;
    v.layer.cornerRadius = 3;
    v.layer.backgroundColor = [NSColor textBackgroundColor].CGColor;
    [v addSubview:v->_image];
    [v addSubview:v->_field];
    [v addSubview:v->_arrow];
    return v;
}

void CocoaBridge::comboex_push_event(HWND hwnd, ComboExEvent event) {
    bool wake = false;
    {
        std::lock_guard lock(m_listview_event_mutex);
        auto& q = m_comboex_events[hwnd];
        if (event.kind == ComboExEvent::EditChange && !q.empty() && q.back().kind == ComboExEvent::EditChange)
            q.back() = std::move(event);
        else
            q.push_back(std::move(event));
        wake = q.size() == 1;
    }
    if (wake && m_listview_wake) m_listview_wake(hwnd);
}

bool CocoaBridge::comboex_take_events(HWND hwnd, std::vector<ComboExEvent>& out) {
    std::lock_guard lock(m_listview_event_mutex);
    auto it = m_comboex_events.find(hwnd);
    if (it == m_comboex_events.end() || it->second.empty()) return false;
    out = std::move(it->second);
    it->second.clear();
    return true;
}

void CocoaBridge::comboex_present(HWND hwnd, const ComboExPresentation& view) {
    if (!m_controls.contains(hwnd)) return;  // no native view (yet)
    ComboExPresentation copy = view;
    vtr_run_on_main_sync(^{
        m_comboex_views[hwnd] = copy;
        auto it = m_controls.find(hwnd);
        if (it == m_controls.end()) return;
        NSView* raw = (__bridge NSView*)it->second;
        if (![raw isKindOfClass:[VtrComboExView class]]) return;
        VtrComboExView* v = (VtrComboExView*)raw;
        v->_suppress = YES;
        NSString* text = [NSString stringWithCharacters:reinterpret_cast<const unichar*>(copy.text.data()) length:copy.text.size()];
        NSText* editor = v->_field.currentEditor;
        if (!editor || ![v->_field.stringValue isEqualToString:text]) v->_field.stringValue = text;
        v->_image.image = vtr_image_from_rgba(copy.rgba, copy.image_cx, copy.image_cy);
        v->_suppress = NO;
    });
}

void CocoaBridge::comboex_popup(HWND hwnd) {
    dispatch_async(dispatch_get_main_queue(), ^{
        auto it = m_controls.find(hwnd);
        auto vit = m_comboex_views.find(hwnd);
        if (it == m_controls.end() || vit == m_comboex_views.end()) return;
        NSView* raw = (__bridge NSView*)it->second;
        if (![raw isKindOfClass:[VtrComboExView class]]) return;
        VtrComboExView* v = (VtrComboExView*)raw;
        NSMenu* menu = [[[NSMenu alloc] initWithTitle:@""] autorelease];
        menu.autoenablesItems = NO;
        const auto& items = vit->second.items;
        NSMenuItem* selected = nil;
        for (usize i = 0; i < items.size(); ++i) {
            const auto& mi = items[i];
            NSString* t = [NSString stringWithCharacters:reinterpret_cast<const unichar*>(mi.text.data()) length:mi.text.size()];
            NSMenuItem* item = [[[NSMenuItem alloc] initWithTitle:t action:@selector(menuChose:) keyEquivalent:@""] autorelease];
            item.target = v;
            item.tag = static_cast<NSInteger>(i);
            item.indentationLevel = std::clamp(mi.indent, 0, 15);
            item.image = vtr_image_from_rgba(mi.rgba, mi.image_cx, mi.image_cy);
            if (static_cast<i32>(i) == vit->second.selected) { item.state = NSControlStateValueOn; selected = item; }
            [menu addItem:item];
        }
        menu.minimumWidth = v.bounds.size.width;
        const BOOL chose = [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(0, v.bounds.size.height + 2) inView:v];
        if (!chose) { ComboExEvent e; e.kind = ComboExEvent::Cancel; comboex_push_event(hwnd, e); }
        (void)selected;
    });
}

} // namespace vitreo::windowing
