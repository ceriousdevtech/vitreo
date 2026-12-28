// SPDX-License-Identifier: LGPL-2.1-only

/// @file cocoa_shell.mm
/// @brief Shell services: clipboard, file dialogs, and shell execute.
///
/// The host-facing services a guest reaches through Win32 that are neither
/// windowing nor input: NSPasteboard behind the clipboard APIs,
/// NSOpenPanel/NSSavePanel behind the common file dialogs, and NSWorkspace
/// behind ShellExecute.
///
/// Split out of cocoa_bridge.mm, which was 8,675 lines. These are CocoaBridge
/// methods defined in a separate translation unit; the class is unchanged.

#import <Cocoa/Cocoa.h>
#import <QuartzCore/CATransaction.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CAShapeLayer.h>
#import <objc/runtime.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include "windowing/cocoa/objc_helpers.h"
#include "vitreo/case_fold.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "windowing/cocoa/app_icon_presentation.hpp"
#include <cstdio>
#include <spawn.h>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <sys/wait.h>

extern char** environ;
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <algorithm>
#include <CoreFoundation/CFRunLoop.h>
#include <CoreGraphics/CGEventSource.h>
#include <mach/mach_time.h>

/// OK / Cancel for the modal color panel; closing the panel cancels.
@interface VtrColorPanelTarget : NSObject
- (void)accept:(id)sender;
- (void)cancel:(id)sender;
- (void)panelWillClose:(NSNotification*)note;
@end

@implementation VtrColorPanelTarget
- (void)accept:(id)sender {
    (void)sender;
    [NSApp stopModalWithCode:NSModalResponseOK];
}
- (void)cancel:(id)sender {
    (void)sender;
    [NSApp stopModalWithCode:NSModalResponseCancel];
}
- (void)panelWillClose:(NSNotification*)note {
    (void)note;
    if ([NSApp modalWindow] == [NSColorPanel sharedColorPanel]) {
        [NSApp stopModalWithCode:NSModalResponseCancel];
    }
}
@end

/// Keeps an Open/Save panel inside the capsule's drives. Items outside are
/// disabled (folders above a drive root stay enabled so the user can navigate
/// down to it), and a choice outside is refused with an error the panel shows
/// as its own alert, leaving the panel open.
/// Keeps an IFileDialogCustomize radio button list mutually exclusive.
@interface VtrRadioListTarget : NSObject
@property(nonatomic, retain) NSArray<NSButton*>* buttons;
- (void)picked:(NSButton*)sender;
@end
@implementation VtrRadioListTarget
- (void)picked:(NSButton*)sender {
    for (NSButton* b in self.buttons) [b setState:b == sender ? NSControlStateValueOn : NSControlStateValueOff];
}
- (void)dealloc { [_buttons release]; [super dealloc]; }
@end

@interface VtrCapsulePanelDelegate : NSObject <NSOpenSavePanelDelegate>
- (instancetype)initWithRoots:(NSArray<NSString*>*)roots;
@end

@implementation VtrCapsulePanelDelegate {
    NSArray<NSString*>* _roots;
}

- (instancetype)initWithRoots:(NSArray<NSString*>*)roots {
    if ((self = [super init])) _roots = [roots copy];
    return self;
}

static NSString* vtr_resolved_path(NSURL* url) {
    return [[[url URLByResolvingSymlinksInPath] path] stringByStandardizingPath];
}

- (BOOL)isInside:(NSString*)path {
    for (NSString* root in _roots) {
        if ([path isEqualToString:root] ||
            [path hasPrefix:[root stringByAppendingString:@"/"]]) {
            return YES;
        }
    }
    return NO;
}

- (BOOL)isAncestorOfRoot:(NSString*)path {
    NSString* prefix = [path hasSuffix:@"/"] ? path : [path stringByAppendingString:@"/"];
    for (NSString* root in _roots) {
        if ([root hasPrefix:prefix]) return YES;
    }
    return NO;
}

- (BOOL)panel:(id)sender shouldEnableURL:(NSURL*)url {
    NSString* path = vtr_resolved_path(url);
    return [self isInside:path] || [self isAncestorOfRoot:path];
}

- (BOOL)panel:(id)sender validateURL:(NSURL*)url error:(NSError**)outError {
    if ([self isInside:vtr_resolved_path(url)]) return YES;
    if (outError) {
        NSString* app = [[NSProcessInfo processInfo] processName];
        *outError = [NSError
            errorWithDomain:NSCocoaErrorDomain
                       code:NSFileReadNoPermissionError
                   userInfo:@{
                       NSLocalizedDescriptionKey: [NSString stringWithFormat:
                           @"“%@” isn’t available to %@.", [url lastPathComponent], app],
                       NSLocalizedRecoverySuggestionErrorKey:
                           @"This app runs in its own container and can only open items inside it. "
                            "Choose a location inside the app’s drives.",
                   }];
    }
    return NO;
}
@end

namespace vitreo::windowing {

// =============================================================================
// Native Delegation: Clipboard (NSPasteboard)
// =============================================================================

bool CocoaBridge::clipboard_set_text(const std::string& utf8_text) {
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        NSString* str = [NSString stringWithUTF8String:utf8_text.c_str()];
        return [pb setString:str forType:NSPasteboardTypeString];
    }
}

std::string CocoaBridge::clipboard_get_text() {
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        NSString* str = [pb stringForType:NSPasteboardTypeString];
        if (str) {
            return std::string([str UTF8String]);
        }
        return {};
    }
}

i64 CocoaBridge::clipboard_change_count() {
    @autoreleasepool {
        return static_cast<i64>([[NSPasteboard generalPasteboard] changeCount]);
    }
}

void CocoaBridge::clipboard_clear() {
    @autoreleasepool {
        [[NSPasteboard generalPasteboard] clearContents];
    }
}


// =============================================================================
// Native Delegation: Color dialog (NSColorPanel)
// =============================================================================


CocoaBridge::ColorDialogResult CocoaBridge::show_color_dialog(u32 initial_colorref) {
    if (![NSThread isMainThread]) {
        __block ColorDialogResult result;
        vtr_run_on_main_sync(^{
            result = show_color_dialog(initial_colorref);
        });
        return result;
    }
    ColorDialogResult result;
    @autoreleasepool {
        ensure_app_initialized();
        NSColorPanel* panel = [NSColorPanel sharedColorPanel];
        [panel setShowsAlpha:NO];
        [panel setContinuous:YES];
        [panel setColor:[NSColor colorWithSRGBRed:(initial_colorref & 0xFF) / 255.0
                                            green:((initial_colorref >> 8) & 0xFF) / 255.0
                                             blue:((initial_colorref >> 16) & 0xFF) / 255.0
                                            alpha:1.0]];

        VtrColorPanelTarget* target = [[VtrColorPanelTarget alloc] init];
        NSView* buttons = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 220, 40)];
        NSButton* cancel = [NSButton buttonWithTitle:@"Cancel" target:target
                                              action:@selector(cancel:)];
        [cancel setKeyEquivalent:@"\033"];
        [cancel setFrame:NSMakeRect(20, 6, 90, 28)];
        NSButton* ok = [NSButton buttonWithTitle:@"OK" target:target
                                          action:@selector(accept:)];
        [ok setKeyEquivalent:@"\r"];
        [ok setFrame:NSMakeRect(115, 6, 90, 28)];
        [buttons addSubview:cancel];
        [buttons addSubview:ok];
        [panel setAccessoryView:buttons];
        [[NSNotificationCenter defaultCenter]
            addObserver:target selector:@selector(panelWillClose:)
                   name:NSWindowWillCloseNotification object:panel];

        // ChooseColor is modal to its owner: give key status back to the
        // window that had it once the panel ends.
        NSWindow* const previous_key = [NSApp keyWindow];
        request_panel_activation();
        const NSModalResponse response = [NSApp runModalForWindow:panel];

        [[NSNotificationCenter defaultCenter] removeObserver:target];
        [panel setAccessoryView:nil];
        [panel orderOut:nil];
        if (previous_key != nil && previous_key != panel && [previous_key isVisible]) {
            [previous_key makeKeyAndOrderFront:nil];
        }
        if (response == NSModalResponseOK) {
            NSColor* color = [[panel color] colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
            if (color != nil) {
                const auto channel = [](CGFloat v) {
                    return static_cast<u32>(std::lround(std::clamp<CGFloat>(v, 0, 1) * 255.0));
                };
                result.ok = true;
                result.colorref = channel([color redComponent]) |
                                  (channel([color greenComponent]) << 8) |
                                  (channel([color blueComponent]) << 16);
            }
        }
    }
    return result;
}

// =============================================================================
// Native Delegation: File Dialogs (NSOpenPanel / NSSavePanel)
// =============================================================================

CocoaBridge::FileDialogResult CocoaBridge::show_open_file_dialog(
    const std::string& initial_dir,
    const std::string& filter,
    const std::string& title) {
    if (![NSThread isMainThread]) {
        __block FileDialogResult result;
        vtr_run_on_main_sync(^{
            result = show_open_file_dialog(initial_dir, filter, title);
        });
        return result;
    }
    FileDialogResult result;
    @autoreleasepool {
        ensure_app_initialized();

        NSOpenPanel* panel = [NSOpenPanel openPanel];
        [panel setCanChooseFiles:YES];
        [panel setCanChooseDirectories:NO];
        [panel setAllowsMultipleSelection:NO];

        if (!title.empty()) {
            [panel setTitle:[NSString stringWithUTF8String:title.c_str()]];
        }

        if (!initial_dir.empty()) {
            // Use home directory as base for sandboxed path
            NSString* dir = [NSString stringWithUTF8String:initial_dir.c_str()];
            [panel setDirectoryURL:[NSURL fileURLWithPath:dir]];
        }

        // Parse filter for file types (e.g., "*.txt;*.doc" → ["txt", "doc"])
        if (!filter.empty() && filter != "*.*") {
            NSMutableArray<NSString*>* types = [NSMutableArray array];
            // Simple parser: extract extensions from patterns like "*.ext"
            std::string f = filter;
            size_t pos = 0;
            while ((pos = f.find("*.")) != std::string::npos) {
                f = f.substr(pos + 2);
                size_t end = f.find_first_of(";|,");
                std::string ext = (end != std::string::npos) ? f.substr(0, end) : f;
                if (!ext.empty() && ext != "*") {
                    [types addObject:[NSString stringWithUTF8String:ext.c_str()]];
                }
                if (end == std::string::npos) break;
                f = f.substr(end + 1);
            }
            if ([types count] > 0) {
                [panel setAllowedFileTypes:types];
            }
        }

        request_panel_activation();
        NSModalResponse resp = [panel runModal];
        if (resp == NSModalResponseOK && [[panel URLs] count] > 0) {
            NSString* path = [[[panel URLs] firstObject] path];
            result.ok = true;
            result.selected_path = std::string([path UTF8String]);
        }
    }
    return result;
}

CocoaBridge::ItemDialogResult CocoaBridge::show_item_dialog(
    const ItemDialogRequest& request) {
    if (![NSThread isMainThread]) {
        __block ItemDialogResult result;
        vtr_run_on_main_sync(^{
            result = show_item_dialog(request);
        });
        return result;
    }
    ItemDialogResult result;
    @autoreleasepool {
        ensure_app_initialized();
        NSSavePanel* panel = nil;
        if (request.save) {
            panel = [NSSavePanel savePanel];
            if (!request.file_name.empty()) {
                [panel setNameFieldStringValue:
                    [NSString stringWithUTF8String:request.file_name.c_str()]];
            }
            if (!request.file_name_label.empty()) {
                [panel setNameFieldLabel:
                    [NSString stringWithUTF8String:request.file_name_label.c_str()]];
            }
        } else {
            NSOpenPanel* open = [NSOpenPanel openPanel];
            [open setCanChooseFiles:!request.pick_folders];
            [open setCanChooseDirectories:request.pick_folders];
            [open setAllowsMultipleSelection:request.multi_select];
            [open setResolvesAliases:YES];
            panel = open;
        }
        [panel setCanCreateDirectories:YES];
        [panel setShowsHiddenFiles:request.show_hidden];
        if (!request.title.empty()) {
            // Modern panels have no title bar; the title is the message line.
            NSString* title = [NSString stringWithUTF8String:request.title.c_str()];
            [panel setTitle:title];
            [panel setMessage:title];
        }
        if (!request.ok_label.empty()) {
            [panel setPrompt:[NSString stringWithUTF8String:request.ok_label.c_str()]];
        }
        if (!request.initial_dir.empty()) {
            [panel setDirectoryURL:[NSURL fileURLWithPath:
                [NSString stringWithUTF8String:request.initial_dir.c_str()]]];
        }
        NSMutableArray<NSString*>* types = [NSMutableArray array];
        bool any_type = request.extensions.empty();
        for (const auto& extension : request.extensions) {
            if (extension.empty() || extension == "*") { any_type = true; break; }
            [types addObject:[NSString stringWithUTF8String:extension.c_str()]];
        }
        if (!any_type && [types count] > 0 && !request.pick_folders) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            [panel setAllowedFileTypes:types];
#pragma clang diagnostic pop
        }
        VtrCapsulePanelDelegate* capsule_delegate = nil;
        if (!request.allowed_roots.empty()) {
            NSMutableArray<NSString*>* roots = [NSMutableArray array];
            for (const auto& root : request.allowed_roots) {
                NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:root.c_str()]];
                [roots addObject:vtr_resolved_path(url)];
            }
            capsule_delegate = [[VtrCapsulePanelDelegate alloc] initWithRoots:roots];
            [panel setDelegate:capsule_delegate];
        }
        // IFileDialogCustomize: the controls go in the accessory view, in
        // the order they were added; a visual group is a titled box around
        // its members. What the user changes is read back below.
        using Kind = ItemDialogRequest::ControlKind;
        struct Presented { u32 id; Kind kind; NSView* view; std::vector<u32> item_ids; };
        std::vector<Presented> presented;
        NSMutableArray* keep_alive = [NSMutableArray array];
        if (!request.controls.empty()) {
            NSStackView* root = [NSStackView stackViewWithViews:@[]];
            [root setOrientation:NSUserInterfaceLayoutOrientationVertical];
            [root setAlignment:NSLayoutAttributeLeading];
            [root setSpacing:6];
            [root setEdgeInsets:NSEdgeInsetsMake(8, 12, 8, 12)];
            std::unordered_map<u32, NSStackView*> groups;   // group ID + 1 -> its member stack
            const auto label_view = [](const std::string& text) {
                NSTextField* label = [NSTextField labelWithString:[NSString stringWithUTF8String:text.c_str()]];
                return label;
            };
            const auto row = [](NSView* left, NSView* right) {
                NSStackView* r = [NSStackView stackViewWithViews:left ? @[left, right] : @[right]];
                [r setOrientation:NSUserInterfaceLayoutOrientationHorizontal];
                [r setSpacing:6];
                return r;
            };
            for (const auto& c : request.controls) {
                NSStackView* into = root;
                if (c.group != 0) {
                    if (auto g = groups.find(c.group); g != groups.end()) into = g->second;
                }
                NSView* view = nil;
                NSView* control = nil;
                std::vector<u32> item_ids;
                // Control labels take Win32 mnemonics: "&x" underlines x and
                // "&&" is a literal ampersand. An edit box's text is not a label.
                const auto strip_mnemonic = [](const std::string& text) {
                    std::string out;
                    for (usize i = 0; i < text.size(); ++i) {
                        if (text[i] == '&' && i + 1 < text.size()) ++i;
                        out.push_back(text[i]);
                    }
                    return out;
                };
                const std::string shown = c.kind == Kind::EditBox ? c.label : strip_mnemonic(c.label);
                NSString* label = [NSString stringWithUTF8String:shown.c_str()];
                switch (c.kind) {
                case Kind::CheckButton: {
                    NSButton* b = [NSButton checkboxWithTitle:label target:nil action:nil];
                    [b setState:c.checked ? NSControlStateValueOn : NSControlStateValueOff];
                    view = control = b;
                    break;
                }
                case Kind::PushButton: {
                    NSButton* b = [NSButton buttonWithTitle:label target:nil action:nil];
                    view = control = b;
                    break;
                }
                case Kind::ComboBox: case Kind::OpenDropDown: case Kind::Menu: {
                    const bool menu = c.kind == Kind::Menu;
                    NSPopUpButton* p = [[[NSPopUpButton alloc] initWithFrame:NSMakeRect(0, 0, 200, 24)
                                                                   pullsDown:menu] autorelease];
                    if (menu) [p addItemWithTitle:label];
                    for (const auto& [id, text] : c.items) {
                        [p addItemWithTitle:[NSString stringWithUTF8String:text.c_str()]];
                        item_ids.push_back(id);
                        if (!menu && static_cast<i64>(id) == c.selected) [p selectItemAtIndex:[p numberOfItems] - 1];
                    }
                    if (!menu && c.selected < 0 && c.kind == Kind::ComboBox) [p selectItemAtIndex:-1];
                    control = p;
                    view = (!menu && !c.label.empty()) ? row(label_view(shown), p) : p;
                    break;
                }
                case Kind::RadioList: {
                    NSStackView* list = [NSStackView stackViewWithViews:@[]];
                    [list setOrientation:NSUserInterfaceLayoutOrientationVertical];
                    [list setAlignment:NSLayoutAttributeLeading];
                    VtrRadioListTarget* target = [[[VtrRadioListTarget alloc] init] autorelease];
                    NSMutableArray<NSButton*>* buttons = [NSMutableArray array];
                    for (const auto& [id, text] : c.items) {
                        NSButton* r = [NSButton radioButtonWithTitle:[NSString stringWithUTF8String:strip_mnemonic(text).c_str()]
                                                              target:target action:@selector(picked:)];
                        [r setState:static_cast<i64>(id) == c.selected ? NSControlStateValueOn : NSControlStateValueOff];
                        [buttons addObject:r];
                        [list addView:r inGravity:NSStackViewGravityTop];
                        item_ids.push_back(id);
                    }
                    target.buttons = buttons;
                    [keep_alive addObject:target];
                    control = list;
                    view = c.label.empty() ? list : row(label_view(shown), list);
                    break;
                }
                case Kind::EditBox: {
                    NSTextField* f = [NSTextField textFieldWithString:label];
                    [f setFrameSize:NSMakeSize(220, 22)];
                    [[f.widthAnchor constraintGreaterThanOrEqualToConstant:200] setActive:YES];
                    control = f;
                    view = f;
                    break;
                }
                case Kind::Separator: {
                    NSBox* line = [[[NSBox alloc] initWithFrame:NSMakeRect(0, 0, 200, 1)] autorelease];
                    [line setBoxType:NSBoxSeparator];
                    view = line;
                    break;
                }
                case Kind::Text:
                    view = label_view(shown);
                    break;
                case Kind::VisualGroup: {
                    NSStackView* members = [NSStackView stackViewWithViews:@[]];
                    [members setOrientation:NSUserInterfaceLayoutOrientationVertical];
                    [members setAlignment:NSLayoutAttributeLeading];
                    [members setEdgeInsets:NSEdgeInsetsMake(0, 12, 0, 0)];
                    NSStackView* box = [NSStackView stackViewWithViews:@[label_view(shown), members]];
                    [box setOrientation:NSUserInterfaceLayoutOrientationVertical];
                    [box setAlignment:NSLayoutAttributeLeading];
                    groups[c.id + 1] = members;
                    view = box;
                    control = box;
                    break;
                }
                }
                if (view == nil) continue;
                if (!c.enabled) {
                    if ([control isKindOfClass:[NSControl class]]) [(NSControl*)control setEnabled:NO];
                    for (NSView* sub in [control subviews])
                        if ([sub isKindOfClass:[NSControl class]]) [(NSControl*)sub setEnabled:NO];
                }
                [into addView:view inGravity:NSStackViewGravityTop];
                presented.push_back({c.id, c.kind, control, std::move(item_ids)});
            }
            [root setFrameSize:[root fittingSize]];
            [panel setAccessoryView:root];
            if (!request.save) [(NSOpenPanel*)panel setAccessoryViewDisclosed:YES];
        }
        request_panel_activation();
        const NSModalResponse response = [panel runModal];
        [panel setDelegate:nil];
        for (const auto& p : presented) {
            ItemDialogResult::ControlValue value;
            value.id = p.id;
            switch (p.kind) {
            case Kind::CheckButton:
                value.checked = [(NSButton*)p.view state] == NSControlStateValueOn ? 1u : 0u;
                break;
            case Kind::EditBox:
                value.text = [[(NSTextField*)p.view stringValue] UTF8String];
                break;
            case Kind::ComboBox: case Kind::OpenDropDown: {
                const NSInteger index = [(NSPopUpButton*)p.view indexOfSelectedItem];
                if (index >= 0 && static_cast<usize>(index) < p.item_ids.size())
                    value.selected = p.item_ids[static_cast<usize>(index)];
                break;
            }
            case Kind::RadioList: {
                usize k = 0;
                for (NSView* r in [(NSStackView*)p.view views]) {
                    if (k < p.item_ids.size() && [(NSButton*)r state] == NSControlStateValueOn)
                        value.selected = p.item_ids[k];
                    ++k;
                }
                break;
            }
            default:
                continue;
            }
            result.controls.push_back(std::move(value));
        }
        if (response == NSModalResponseOK) {
            if (request.save) {
                if (NSURL* url = [panel URL]) {
                    result.paths.emplace_back([[url path] UTF8String]);
                }
            } else {
                for (NSURL* url in [(NSOpenPanel*)panel URLs]) {
                    result.paths.emplace_back([[url path] UTF8String]);
                }
            }
            result.ok = !result.paths.empty();
        }
    }
    return result;
}

CocoaBridge::FileDialogResult CocoaBridge::show_save_file_dialog(
    const std::string& initial_dir,
    const std::string& default_name,
    const std::string& filter,
    const std::string& title) {
    if (![NSThread isMainThread]) {
        __block FileDialogResult result;
        vtr_run_on_main_sync(^{
            result = show_save_file_dialog(initial_dir, default_name, filter, title);
        });
        return result;
    }
    FileDialogResult result;
    @autoreleasepool {
        ensure_app_initialized();

        NSSavePanel* panel = [NSSavePanel savePanel];
        [panel setCanCreateDirectories:YES];

        if (!title.empty()) {
            [panel setTitle:[NSString stringWithUTF8String:title.c_str()]];
        }

        if (!default_name.empty()) {
            [panel setNameFieldStringValue:[NSString stringWithUTF8String:default_name.c_str()]];
        }

        if (!initial_dir.empty()) {
            NSString* dir = [NSString stringWithUTF8String:initial_dir.c_str()];
            [panel setDirectoryURL:[NSURL fileURLWithPath:dir]];
        }

        if (!filter.empty() && filter != "*.*") {
            NSMutableArray<NSString*>* types = [NSMutableArray array];
            std::string f = filter;
            size_t pos = 0;
            while ((pos = f.find("*.")) != std::string::npos) {
                f = f.substr(pos + 2);
                size_t end = f.find_first_of(";|,");
                std::string ext = (end != std::string::npos) ? f.substr(0, end) : f;
                if (!ext.empty() && ext != "*") {
                    [types addObject:[NSString stringWithUTF8String:ext.c_str()]];
                }
                if (end == std::string::npos) break;
                f = f.substr(end + 1);
            }
            if ([types count] > 0) {
                [panel setAllowedFileTypes:types];
            }
        }

        request_panel_activation();
        NSModalResponse resp = [panel runModal];
        if (resp == NSModalResponseOK && [panel URL]) {
            NSString* path = [[panel URL] path];
            result.ok = true;
            result.selected_path = std::string([path UTF8String]);
        }
    }
    return result;
}

// =============================================================================
// Native Delegation: Shell Execute (NSWorkspace)
// =============================================================================

// std::isalnum
#include <cctype>

namespace {
/// The host's default browser: the app https links open with. http links
/// (host_http_handler) and local web documents (host_open_document) both
/// use it, so one choice serves both.
NSURL* host_browser_app() {
    NSURL* probe = [NSURL URLWithString:@"https://example.com"];
    return probe == nil ? nil : [[NSWorkspace sharedWorkspace] URLForApplicationToOpenURL:probe];
}

/// Runs /usr/bin/open with @p args and returns whether it exited 0 (it
/// returns once LaunchServices has accepted or refused the open).
bool run_open(std::vector<std::string> args) {
    std::vector<char*> argv;
    std::string bin = "/usr/bin/open";
    argv.push_back(bin.data());
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    if (posix_spawn(&pid, bin.c_str(), nullptr, nullptr, argv.data(), environ) != 0) return false;
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
}  // namespace

bool host_open_document(const std::string& host_path, HostDocumentApp app, std::string& app_name) {
    std::string app_path;
    @autoreleasepool {
        NSURL* app_url = nil;
        if (app == HostDocumentApp::Browser) {
            app_url = host_browser_app();
        } else if (app == HostDocumentApp::TextEditor) {
            app_url = [[NSWorkspace sharedWorkspace] URLForApplicationToOpenContentType:UTTypePlainText];
        } else if (!host_path.empty()) {
            NSURL* file = [NSURL fileURLWithPath:[NSString stringWithUTF8String:host_path.c_str()]];
            if (file != nil) app_url = [[NSWorkspace sharedWorkspace] URLForApplicationToOpenURL:file];
        }
        if (app_url == nil) {
            app_name = app == HostDocumentApp::Browser ? "default browser"
                     : app == HostDocumentApp::TextEditor ? "default text editor" : "default app";
            return false;
        }
        app_path = app_url.path.UTF8String;
        NSString* display = [[NSFileManager defaultManager] displayNameAtPath:app_url.path];
        app_name = display != nil ? std::string(display.UTF8String) : app_path;
    }
    if (host_path.empty()) return run_open({"-a", app_path});
    return run_open({"-a", app_path, host_path});
}

bool host_open_url(const std::string& url) {
    return !url.empty() && run_open({url});
}

HostHttpHandler host_http_handler() {
    HostHttpHandler handler;
    @autoreleasepool {
        NSURL* app = host_browser_app();
        if (app == nil) return handler;
        NSString* display = [[NSFileManager defaultManager] displayNameAtPath:app.path];
        if (display == nil || display.length == 0) return handler;
        NSString* trimmed = display;
        if ([trimmed hasSuffix:@".app"]) {
            trimmed = [trimmed substringToIndex:trimmed.length - 4];
        }
        NSBundle* bundle = [NSBundle bundleWithURL:app];
        NSString* exe = bundle.executablePath;
        if (exe == nil || exe.length == 0) return handler;
        handler.display_name = std::string(trimmed.UTF8String);
        handler.host_executable = std::string(exe.UTF8String);
        handler.guest_executable =
            "C:\\Program Files\\" + handler.display_name + "\\" +
            handler.display_name + ".exe";
        handler.command = "\"" + handler.guest_executable + "\" -- \"%1\"";
    }
    return handler;
}

bool launch_host_http_handler(const std::string& guest_executable,
                                 const std::string& parameters) {
    const HostHttpHandler handler = host_http_handler();
    if (handler.host_executable.empty() || handler.guest_executable.empty()) {
        return false;
    }
    if (!ascii_iequals(guest_executable, handler.guest_executable)) return false;

    std::vector<std::string> stored;
    std::string cur;
    bool quoted = false;
    for (char c : parameters) {
        if (c == '"') {
            quoted = !quoted;
            continue;
        }
        if (!quoted && (c == ' ' || c == '\t')) {
            if (!cur.empty()) {
                stored.push_back(std::move(cur));
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) stored.push_back(std::move(cur));

    std::string bin = handler.host_executable;
    std::vector<char*> argv;
    argv.push_back(bin.data());
    for (auto& arg : stored) argv.push_back(arg.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, bin.c_str(), nullptr, nullptr, argv.data(),
                               environ);
    std::fprintf(stderr,
                 "[vitreo] ShellExecute host browser '%s' (%s) params='%s' -> %s\n",
                 handler.display_name.c_str(), bin.c_str(), parameters.c_str(),
                 rc == 0 ? "spawned" : "FAILED");
    if (rc != 0) return false;
    std::thread([pid] {
        int status = 0;
        (void)waitpid(pid, &status, 0);
    }).detach();
    return true;
}

bool CocoaBridge::shell_open(const std::string& target) {
    if (target.empty()) return false;

    // ShellExecute is called on a guest thread that may be holding a lock and
    // may not return to the AppKit run loop. Queueing NSWorkspace on the main
    // queue left the open sitting there. One guest reported
    // that the redirect had started, and the Mac browser never appeared.
    //
    // /usr/bin/open asks LaunchServices and returns. Spawn it off the guest
    // thread and reap it so the verb stays asynchronous, matching ShellExecute.
    std::thread([target] {
        std::string arg = target;
        char* argv[] = {const_cast<char*>("/usr/bin/open"), arg.data(), nullptr};
        pid_t pid = 0;
        const int rc = posix_spawn(&pid, "/usr/bin/open", nullptr, nullptr,
                                   argv, environ);
        std::fprintf(stderr, "[vitreo] shell_open '%s' -> %s\n",
                     target.c_str(), rc == 0 ? "spawned" : "FAILED");
        if (rc == 0) {
            int status = 0;
            (void)waitpid(pid, &status, 0);
        }
    }).detach();
    return true;
}
} // namespace vitreo::windowing
