// SPDX-License-Identifier: LGPL-2.1-only

/// @file cocoa_font_dialog.mm
/// @brief ChooseFont's native panel: NSFontPanel run modally with OK and
///        Cancel, as ChooseColor runs NSColorPanel (cocoa_shell.mm).
///
/// The panel is AppKit's (stock dialogs are native panels). It starts on the
/// font comdlg32 passes, tracks the user's choice through NSFontManager's
/// changeFont: / changeAttributes: messages, and reports the family, face,
/// size, weight, slant and -- for CF_EFFECTS -- underline, strikeout and text
/// colour.

#import <Cocoa/Cocoa.h>
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "windowing/cocoa/objc_helpers.h"

#include <algorithm>
#include <cmath>

@interface VtrFontPanelTarget : NSObject
@property(strong) NSFont* font;
@property(strong) NSDictionary* attributes;
@end

@implementation VtrFontPanelTarget
- (void)changeFont:(id)sender {
    self.font = [sender convertFont:self.font];
}
- (void)changeAttributes:(id)sender {
    self.attributes = [sender convertAttributes:self.attributes ? self.attributes : @{}];
}
- (NSFontPanelModeMask)validModesForFontPanel:(NSFontPanel*)fontPanel {
    return NSFontPanelModeMaskFace | NSFontPanelModeMaskSize | NSFontPanelModeMaskCollection |
           NSFontPanelModeMaskUnderlineEffect | NSFontPanelModeMaskStrikethroughEffect |
           NSFontPanelModeMaskTextColorEffect;
}
- (void)accept:(id)sender { [NSApp stopModalWithCode:NSModalResponseOK]; }
- (void)cancel:(id)sender { [NSApp stopModalWithCode:NSModalResponseCancel]; }
- (void)panelWillClose:(NSNotification*)note { [NSApp stopModalWithCode:NSModalResponseCancel]; }
@end

namespace vitreo::windowing {

namespace {

/// NSFontManager's 0..15 weight scale onto LOGFONT weights (5 = regular,
/// 9 = bold in AppKit's scale).
u32 logfont_weight(NSInteger w) {
    static constexpr u32 kWeights[16] = {100, 100, 200, 300, 300, 400, 500, 500,
                                         600, 700, 700, 800, 900, 900, 900, 900};
    return kWeights[std::clamp<NSInteger>(w, 0, 15)];
}

NSInteger appkit_weight(u32 w) {
    if (w == 0) return 5;
    if (w <= 150) return 1;
    if (w <= 250) return 2;
    if (w <= 350) return 3;
    if (w <= 450) return 5;
    if (w <= 550) return 6;
    if (w <= 650) return 8;
    if (w <= 750) return 9;
    if (w <= 850) return 11;
    return 12;
}

NSColor* to_color(u32 colorref) {
    return [NSColor colorWithSRGBRed:(colorref & 0xFF) / 255.0 green:((colorref >> 8) & 0xFF) / 255.0
                                blue:((colorref >> 16) & 0xFF) / 255.0 alpha:1.0];
}

u32 to_colorref(NSColor* color) {
    NSColor* rgb = [color colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
    if (rgb == nil) return 0;
    const auto channel = [](CGFloat v) {
        return static_cast<u32>(std::lround(std::clamp<CGFloat>(v, 0, 1) * 255.0));
    };
    return channel([rgb redComponent]) | (channel([rgb greenComponent]) << 8) |
           (channel([rgb blueComponent]) << 16);
}

}  // namespace

CocoaBridge::FontDialogResult CocoaBridge::show_font_dialog(const FontDialogChoice& initial,
                                                            bool effects) {
    if (![NSThread isMainThread]) {
        __block FontDialogResult result;
        vtr_run_on_main_sync(^{
            result = show_font_dialog(initial, effects);
        });
        return result;
    }
    FontDialogResult result;
    @autoreleasepool {
        ensure_app_initialized();
        NSFontManager* manager = [NSFontManager sharedFontManager];
        NSString* family = [NSString stringWithUTF8String:initial.family.c_str()];
        NSFontTraitMask traits = initial.italic ? NSItalicFontMask : 0;
        NSFont* font = family.length != 0
            ? [manager fontWithFamily:family traits:traits weight:appkit_weight(initial.weight)
                                 size:initial.points]
            : nil;
        if (font == nil) font = [NSFont systemFontOfSize:initial.points > 0 ? initial.points : 12.0];

        VtrFontPanelTarget* target = [[VtrFontPanelTarget alloc] init];
        target.font = font;
        NSMutableDictionary* attrs = [NSMutableDictionary dictionary];
        if (effects) {
            if (initial.underline) attrs[NSUnderlineStyleAttributeName] = @(NSUnderlineStyleSingle);
            if (initial.strikeout) attrs[NSStrikethroughStyleAttributeName] = @(NSUnderlineStyleSingle);
            attrs[NSForegroundColorAttributeName] = to_color(initial.colorref);
        }
        target.attributes = attrs;
        const id previous_target = [manager target];
        [manager setTarget:target];
        [manager setSelectedFont:font isMultiple:NO];
        [manager setSelectedAttributes:attrs isMultiple:NO];

        NSFontPanel* panel = [manager fontPanel:YES];
        NSView* buttons = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 220, 40)];
        NSButton* cancel = [NSButton buttonWithTitle:@"Cancel" target:target action:@selector(cancel:)];
        [cancel setKeyEquivalent:@"\033"];
        [cancel setFrame:NSMakeRect(20, 6, 90, 28)];
        NSButton* ok = [NSButton buttonWithTitle:@"OK" target:target action:@selector(accept:)];
        [ok setKeyEquivalent:@"\r"];
        [ok setFrame:NSMakeRect(115, 6, 90, 28)];
        [buttons addSubview:cancel];
        [buttons addSubview:ok];
        [panel setAccessoryView:buttons];
        [[NSNotificationCenter defaultCenter] addObserver:target selector:@selector(panelWillClose:)
                                                     name:NSWindowWillCloseNotification object:panel];
        NSWindow* const previous_key = [NSApp keyWindow];
        request_panel_activation();
        const NSModalResponse response = [NSApp runModalForWindow:panel];
        [[NSNotificationCenter defaultCenter] removeObserver:target];
        [panel setAccessoryView:nil];
        [panel orderOut:nil];
        [manager setTarget:previous_target];
        if (previous_key != nil && previous_key != panel && [previous_key isVisible]) {
            [previous_key makeKeyAndOrderFront:nil];
        }
        if (response == NSModalResponseOK && target.font != nil) {
            NSFont* chosen = target.font;
            result.ok = true;
            result.choice.family = [[chosen familyName] UTF8String] ?: "";
            NSString* face = [[chosen fontDescriptor] objectForKey:NSFontFaceAttribute];
            result.choice.style = face != nil ? std::string([face UTF8String]) : std::string();
            result.choice.points = [chosen pointSize];
            result.choice.weight = logfont_weight([manager weightOfFont:chosen]);
            result.choice.italic = ([manager traitsOfFont:chosen] & NSItalicFontMask) != 0;
            if (effects) {
                NSDictionary* a = target.attributes;
                result.choice.underline = [a[NSUnderlineStyleAttributeName] integerValue] != 0;
                result.choice.strikeout = [a[NSStrikethroughStyleAttributeName] integerValue] != 0;
                NSColor* color = a[NSForegroundColorAttributeName];
                result.choice.colorref = color != nil ? to_colorref(color) : initial.colorref;
            }
        }
    }
    return result;
}

}  // namespace vitreo::windowing
