// SPDX-License-Identifier: LGPL-2.1-only

/// @file cocoa_menu.mm
/// @brief The native macOS menu bar, driven by Win32 menu APIs.
///
/// Win32 gives each top-level window its own menu, owned by that window;
/// macOS has one menu bar owned by the application and swapped as focus
/// moves. Every function here bridges that difference -- a guest calling
/// AppendMenu or CheckMenuItem addresses its own window's menu, and the
/// result has to land on the single shared bar.
///
/// Split out of cocoa_bridge.mm. All methods here are declared in
/// cocoa_bridge.hpp, so this file adds no interface of its own.

#import <Cocoa/Cocoa.h>
#import <QuartzCore/CATransaction.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CAShapeLayer.h>
#import <objc/runtime.h>
#include "windowing/cocoa/objc_helpers.h"
#include "windowing/cocoa/cocoa_frame_generation.h"
#include "windowing/cocoa/cocoa_frame_limit.h"
#include "windowing/cocoa/cocoa_perf_overlay.h"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "windowing/cocoa/app_icon_presentation.hpp"
#include <string>
#include <cstring>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <algorithm>
#include <CoreFoundation/CFRunLoop.h>
#include <CoreGraphics/CGEventSource.h>
#include <mach/mach_time.h>

#include "windowing/cocoa/objc_helpers.h"
#include "windowing/cocoa/cocoa_bridge.hpp"

void vtr_ensure_enter_full_screen_menu(NSMenu* mainMenu) {
    if (!mainMenu) return;
    NSMenu* viewMenu = nil;
    for (NSMenuItem* item in [mainMenu itemArray]) {
        if ([[item title] isEqualToString:@"View"] && [item hasSubmenu]) {
            viewMenu = [item submenu];
            break;
        }
    }
    if (!viewMenu) {
        NSMenuItem* viewItem = [[NSMenuItem alloc] initWithTitle:@"View"
                                                          action:nil
                                                   keyEquivalent:@""];
        viewMenu = [[NSMenu alloc] initWithTitle:@"View"];
        [viewItem setSubmenu:viewMenu];
        [mainMenu addItem:viewItem];
    }
    vtr_frame_limit_add_menu_item(viewMenu);
    vtr_frame_generation_add_menu_item(viewMenu);
    vtr_perf_overlay_add_menu_item(viewMenu);
    for (NSMenuItem* item in [viewMenu itemArray]) {
        if ([item action] == @selector(toggleFullScreen:)) return;
    }
    if ([viewMenu numberOfItems] > 0) {
        [viewMenu addItem:[NSMenuItem separatorItem]];
    }
    NSMenuItem* fs = [[NSMenuItem alloc] initWithTitle:@"Enter Full Screen"
                                                action:@selector(toggleFullScreen:)
                                         keyEquivalent:@"f"];
    [fs setKeyEquivalentModifierMask:NSEventModifierFlagControl |
                                     NSEventModifierFlagCommand];
    [viewMenu addItem:fs];
}

namespace vitreo::windowing {

// =============================================================================
// Native macOS Menu Bar
// =============================================================================

// The handler array is shared with the event pump, which refreshes each
// handler's queue pointer; see vtr_menu_handlers() in objc_helpers.h.

void CocoaBridge::set_app_name(const std::string& name) {
    vtr_run_on_main_sync(^{
        NSString* appName = [NSString stringWithUTF8String:name.c_str()];
        if (!appName || [appName length] == 0) return;

        // Do this before sharedApplication so AppKit begins with the guest
        // process and application-menu name. LaunchServices independently
        // gets the Dock label from the generated app bundle.
        set_process_application_name(appName);
        ensure_app_initialized();

        // Update the main menu's app menu title
        NSMenu* mainMenu = [NSApp mainMenu];
        if (mainMenu && [[mainMenu itemArray] count] > 0) {
            NSMenuItem* appMenuItem = [[mainMenu itemArray] firstObject];
            [appMenuItem setTitle:appName];
            if ([appMenuItem hasSubmenu]) {
                // Update the "About <name>" and "Quit <name>" items
                NSMenu* appMenu = [appMenuItem submenu];
                [appMenu setTitle:appName];
                for (NSMenuItem* item in [appMenu itemArray]) {
                    NSString* title = [item title];
                    if ([title hasPrefix:@"About "]) {
                        [item setTitle:[NSString stringWithFormat:@"About %@", appName]];
                    } else if ([title hasPrefix:@"Quit "]) {
                        [item setTitle:[NSString stringWithFormat:@"Quit %@", appName]];
                    }
                }
            }
        }

        VITREO_TRACE( "[cocoa] set_app_name: identity='%s' initialized=%s\n",
                     name.c_str(), m_app_initialized ? "yes" : "no");
    });
}

void CocoaBridge::set_app_icon(const std::vector<u8>& ico_data) {
    if (ico_data.empty()) return;

    if (main_bundle_declares_application_icon()) {
        VITREO_TRACE( "[cocoa] set_app_icon: bundle icon is authoritative; "
                     "skipping dynamic override\n");
        m_pending_icon.clear();
        return;
    }

    if (m_app_launched) {
        // App already launched -- apply immediately
        std::vector<u8> data_copy = ico_data;
        vtr_run_on_main_sync(^{
            NSData* ns_data = [NSData dataWithBytes:data_copy.data()
                                             length:data_copy.size()];
            NSImage* source_icon =
                [[[NSImage alloc] initWithData:ns_data] autorelease];
            NSImage* icon = create_macos_presented_app_icon(source_icon);
            if (!icon) icon = source_icon;
            if (icon) {
                [NSApp setApplicationIconImage:icon];
                VITREO_TRACE(
                    "[cocoa] set_app_icon: applied native-presented fallback "
                    "immediately (%zu bytes)\n",
                    data_copy.size());
            }
        });
    } else {
        // Defer until finish_app_launch when the dock tile exists
        m_pending_icon = ico_data;
        VITREO_TRACE( "[cocoa] set_app_icon: deferred %zu bytes until app launch\n",
                     ico_data.size());
    }
}

void CocoaBridge::install_menu_bar(HWND hwnd, const Win32MenuBar& menu_bar) {
    if ([NSThread isMainThread]) {
        store_menu_bar(hwnd, menu_bar);
        return;
    }
    // Every change to a menu shown in the bar republishes the whole bar, and
    // a guest that fills its menus item by item (SetMenuItemInfo for each
    // recent file, language, ...) publishes thousands of times while it
    // starts: rebuilding the native bar synchronously for each one held the
    // guest's UI thread for 15-30 s before its first WM_PAINT. The bar shows
    // only the latest state, so a pending rebuild takes the newest one.
    bool schedule = false;
    {
        std::lock_guard lock(m_menu_bar_mutex);
        m_menu_bars_pending[hwnd] = menu_bar;
        m_menu_bar_pending_last = hwnd;
        schedule = !m_menu_bar_scheduled;
        m_menu_bar_scheduled = true;
    }
    if (!schedule) return;
    vtr_run_on_main_async(^{
        std::unordered_map<HWND, Win32MenuBar> latest;
        HWND last = NULL_HWND;
        {
            std::lock_guard lock(m_menu_bar_mutex);
            m_menu_bar_scheduled = false;
            latest.swap(m_menu_bars_pending);
            last = m_menu_bar_pending_last;
        }
        for (auto& [window, bar] : latest) {
            if (window != last) store_menu_bar(window, std::move(bar));
        }
        if (const auto it = latest.find(last); it != latest.end())
            store_menu_bar(last, std::move(it->second));
    });
}

void CocoaBridge::store_menu_bar(HWND hwnd, Win32MenuBar menu_bar) {
    ensure_app_initialized();
    if (menu_bar.items.empty()) {
        m_window_menu_bars.erase(hwnd);
        if (m_last_menu_bar_hwnd == hwnd) m_last_menu_bar_hwnd = NULL_HWND;
        present_menu_bar();
        return;
    }
    m_window_menu_bars[hwnd] = std::move(menu_bar);
    m_last_menu_bar_hwnd = hwnd;
    // The bar on screen has to be built again; another window's does not.
    if (m_menu_target_hwnd.load(std::memory_order_acquire) == hwnd)
        m_menu_target_hwnd.store(NULL_HWND, std::memory_order_release);
    present_menu_bar();
}

HWND CocoaBridge::menu_bar_window() const {
    const HWND active = active_hwnd();
    HWND hwnd = active;
    for (int depth = 0; hwnd != NULL_HWND && depth < 64; ++depth) {
        if (m_window_menu_bars.contains(hwnd)) return hwnd;
        const auto it = m_windows.find(hwnd);
        if (it == m_windows.end()) break;
        hwnd = it->second.owner;
    }
    // Windows leaves the main window's menu usable while a window without
    // one is active, so it stays up here too.
    const HWND shown = m_menu_target_hwnd.load(std::memory_order_acquire);
    for (const HWND candidate : {shown, m_last_menu_bar_hwnd}) {
        if (candidate == NULL_HWND || !m_window_menu_bars.contains(candidate)) continue;
        const auto it = m_windows.find(candidate);
        if (active == NULL_HWND || (it != m_windows.end() && it->second.visible)) return candidate;
    }
    return NULL_HWND;
}

void CocoaBridge::present_menu_bar() {
    if (!m_app_initialized.load(std::memory_order_acquire) || m_peer_menu_bar_shown) return;
    const HWND hwnd = menu_bar_window();
    if (hwnd != NULL_HWND && hwnd == m_menu_target_hwnd.load(std::memory_order_acquire)) return;
    const auto bar = m_window_menu_bars.find(hwnd);
    if (bar == m_window_menu_bars.end()) {
        // Nothing to take down: the launch menu, or the default one, is up.
        if (m_menu_target_hwnd.load(std::memory_order_acquire) == NULL_HWND &&
            m_menu_items_by_id.empty() && [NSApp mainMenu] != nil) return;
        build_menu_bar(NULL_HWND, Win32MenuBar{});
    } else {
        build_menu_bar(hwnd, bar->second);
    }
    publish_menu_bar();
}

void CocoaBridge::show_peer_menu_bar(const MenuBarPeer& peer, HWND hwnd,
                                     const Win32MenuBar& bar) {
    build_menu_bar(hwnd, bar, &peer);
    m_peer_menu_bar_shown = true;
}

void CocoaBridge::show_own_menu_bar() {
    if (m_peer_menu_bar_shown) {
        m_peer_menu_bar_shown = false;
        const HWND hwnd = menu_bar_window();
        const auto bar = m_window_menu_bars.find(hwnd);
        build_menu_bar(hwnd, bar == m_window_menu_bars.end() ? Win32MenuBar{} : bar->second);
        return;
    }
    present_menu_bar();
}

void CocoaBridge::perform_forwarded_menu_choice(HWND hwnd, u16 item_id, const char* action) {
    if (action != nullptr && action[0] != '\0') {
        // Only the actions build_menu_bar offers in another process's bar.
        for (const SEL allowed : {@selector(cut:), @selector(copy:), @selector(paste:),
                                  @selector(selectAll:), @selector(toggleFullScreen:)}) {
            if (std::strcmp(sel_getName(allowed), action) == 0) {
                [NSApp sendAction:allowed to:nil from:nil];
                return;
            }
        }
        return;
    }
    const auto it = m_menu_items_by_id.find(item_id);
    if (hwnd != m_menu_target_hwnd.load(std::memory_order_acquire) ||
        it == m_menu_items_by_id.end() || !it->second) return;
    // The item itself decides (disabled window, focused text field, ...).
    NSMenuItem* item = (NSMenuItem*)it->second;
    if ([item isEnabled]) [NSApp sendAction:[item action] to:[item target] from:item];
}

/// The name in "Quit <name>": the application's, which the generated bundle
/// carries. Only an unbundled process is named after its window.
static NSString* menu_bar_application_name(NSString* window_title) {
    if (main_bundle_names_application()) {
        NSString* registered = [[NSRunningApplication currentApplication] localizedName];
        if (registered.length) return registered;
    }
    return window_title.length ? window_title : [[NSProcessInfo processInfo] processName];
}

void CocoaBridge::build_menu_bar(HWND hwnd, const Win32MenuBar& menu_bar,
                                 const MenuBarPeer* peer) {
    // Main thread only.
    const bool from_peer = peer != nullptr;
    const MenuBarPeer owner = peer ? *peer : MenuBarPeer{};
    const HWND target_hwnd = hwnd;
    MessageQueue* queue = m_queue;
    ensure_app_initialized();

    for (auto& [id, item] : m_menu_items_by_id) {
        (void)id;
        if (item) CFRelease(item);
    }
    m_menu_items_by_id.clear();

    NSMenu* mainMenu = [[[NSMenu alloc] initWithTitle:@"MainMenu"] autorelease];
    const auto window = from_peer ? m_windows.end() : m_windows.find(target_hwnd);
    NSString* appName = menu_bar_application_name(
        window != m_windows.end() ? to_nsstring(window->second.title) : nil);

    // The application menu. Quit asks the whole application (every process
    // under this Dock tile), whichever process shows the bar.
    {
        NSMenuItem* appMenuItem = [mainMenu addItemWithTitle:appName action:nil keyEquivalent:@""];
        NSMenu* appMenu = [[[NSMenu alloc] initWithTitle:appName] autorelease];
        [appMenu addItemWithTitle:[NSString stringWithFormat:@"Quit %@", appName]
                           action:@selector(terminate:)
                    keyEquivalent:@"q"];
        [appMenuItem setSubmenu:appMenu];
    }

    // A standard action goes to the first responder, which is in the process
    // whose bar this is.
    const auto add_action = [&](NSMenu* menu, NSString* title, SEL action, NSString* key) {
        NSMenuItem* item = [menu addItemWithTitle:title action:action keyEquivalent:key];
        if (!from_peer) return item;
        VtrMenuItemHandler* handler = [[[VtrMenuItemHandler alloc] init] autorelease];
        // Copies: a block in a lambda would keep the lambda's references.
        const MenuBarPeer to = owner;
        const HWND window_hwnd = target_hwnd;
        const SEL chosen = action;
        handler.forward = ^{ vtr_forward_menu_choice(to.pid, to.birth, window_hwnd, 0, chosen); };
        [item setAction:@selector(menuItemClicked:)];
        [item setTarget:handler];
        [item setRepresentedObject:handler];
        return item;
    };

    // A guest-supplied menu owns its command groups. Do not infer missing
    // groups from display labels: shortcuts can live only in ACCEL tables.
    if (menu_bar.items.empty()) {
        NSMenuItem* editItem = [mainMenu addItemWithTitle:@"Edit" action:nil keyEquivalent:@""];
        NSMenu* editMenu = [[[NSMenu alloc] initWithTitle:@"Edit"] autorelease];
        add_action(editMenu, @"Cut", @selector(cut:), @"x");
        add_action(editMenu, @"Copy", @selector(copy:), @"c");
        add_action(editMenu, @"Paste", @selector(paste:), @"v");
        [editMenu addItem:[NSMenuItem separatorItem]];
        add_action(editMenu, @"Select All", @selector(selectAll:), @"a");
        [editItem setSubmenu:editMenu];
    }

    {
        // Preserve the complete guest menu hierarchy, including nested groups.
        auto populate = [&](auto&& self, NSMenu* native, const std::vector<Win32MenuItem>& items) -> void {
            [native setAutoenablesItems:NO];
            for (const auto& child : items) {
                if (child.is_separator) { [native addItem:[NSMenuItem separatorItem]]; continue; }
                NSString* label = strip_win_accelerator(to_nsstring(child.text));
                NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:label action:nil keyEquivalent:@""];
                if (child.is_popup) {
                    NSMenu* nested = [[NSMenu alloc] initWithTitle:label];
                    self(self, nested, child.children);
                    [item setSubmenu:nested];
                    [nested release];
                } else {
                    // An ampersand is a Windows mnemonic, not a Command shortcut.
                    // Translate explicit shortcut hints, preserving modifiers.
                    NSString* key = @"";
                    NSEventModifierFlags modifiers = 0;
                    NSRange tab = [label rangeOfString:@"\t"];
                    if (tab.location != NSNotFound) {
                        NSString* hint = [[label substringFromIndex:tab.location + 1] lowercaseString];
                        NSArray<NSString*>* pieces = [hint componentsSeparatedByString:@"+"];
                        NSString* last = [[pieces lastObject] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
                        if ([pieces containsObject:@"ctrl"]) modifiers |= NSEventModifierFlagCommand;
                        if ([pieces containsObject:@"shift"]) modifiers |= NSEventModifierFlagShift;
                        if ([pieces containsObject:@"alt"]) modifiers |= NSEventModifierFlagOption;
                        if (last.length == 1) key = last;
                        else if ([last hasPrefix:@"f"] && last.length <= 3) {
                            const NSInteger n = [[last substringFromIndex:1] integerValue];
                            if (n >= 1 && n <= 24) key = [NSString stringWithFormat:@"%C", static_cast<unichar>(NSF1FunctionKey + n - 1)];
                        }
                        label = [label substringToIndex:tab.location];
                    }
                    VtrMenuItemHandler* handler = [[VtrMenuItemHandler alloc] init];
                    handler.targetHwnd = target_hwnd;
                    handler.menuItemId = child.id;
                    handler.queue = queue;
                    // Copies: a block in a lambda would keep the lambda's references.
                    const MenuBarPeer to = owner;
                    const HWND window_hwnd = target_hwnd;
                    if (!from_peer) {
                        CocoaBridge* self_bridge = this;
                        handler.available = ^BOOL {
                            const auto it = self_bridge->m_windows.find(window_hwnd);
                            return it == self_bridge->m_windows.end() || !it->second.disabled;
                        };
                    }
                    if (from_peer) {
                        const u16 command = child.id;
                        handler.forward = ^{ vtr_forward_menu_choice(to.pid, to.birth, window_hwnd, command, nullptr); };
                    }
                    [item setTitle:label];
                    [item setAction:@selector(menuItemClicked:)];
                    [item setTarget:handler];
                    [item setTag:child.id];
                    [item setKeyEquivalent:key];
                    [item setKeyEquivalentModifierMask:modifiers];
                    static char handlerKey;
                    objc_setAssociatedObject(item, &handlerKey, handler, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                    [handler release];
                    if (!from_peer) {
                        if (void* old = m_menu_items_by_id[child.id]) CFRelease(old);
                        m_menu_items_by_id[child.id] = (void*)[item retain];
                    }
                }
                [item setState:child.is_checked ? NSControlStateValueOn : NSControlStateValueOff];
                [item setEnabled:!child.is_grayed];
                [native addItem:item];
                [item release];
            }
        };
        populate(populate, mainMenu, menu_bar.items);
    }

    if (from_peer) {
        NSMenu* viewMenu = [[mainMenu itemWithTitle:@"View"] submenu];
        if (viewMenu == nil) {
            viewMenu = [[[NSMenu alloc] initWithTitle:@"View"] autorelease];
            [[mainMenu addItemWithTitle:@"View" action:nil keyEquivalent:@""] setSubmenu:viewMenu];
        }
        if (viewMenu.numberOfItems > 0) [viewMenu addItem:[NSMenuItem separatorItem]];
        NSMenuItem* fs = add_action(viewMenu, @"Enter Full Screen", @selector(toggleFullScreen:), @"f");
        [fs setKeyEquivalentModifierMask:NSEventModifierFlagControl | NSEventModifierFlagCommand];
    } else {
        vtr_ensure_enter_full_screen_menu(mainMenu);
    }

    [NSApp setMainMenu:mainMenu];
    // Another process's bar replaces this one's, which has to be built again.
    m_menu_target_hwnd.store(from_peer ? NULL_HWND : target_hwnd, std::memory_order_release);

    // For non-bundled executables, macOS uses NSProcessInfo.processName for
    // the bold application-menu label.
    if (!from_peer && [appName length] > 0) {
        [[NSProcessInfo processInfo] setValue:appName forKey:@"processName"];
    }
    VITREO_TRACE("[cocoa] menu bar: hwnd=0x%x peer=%d, %zu top-level menus\n",
                 target_hwnd, static_cast<int>(owner.pid), menu_bar.items.size());
}

namespace {
void update_items(std::vector<Win32MenuItem>& items, u16 item_id,
                  const std::function<void(Win32MenuItem&)>& update) {
    for (Win32MenuItem& item : items) {
        if (item.is_popup) update_items(item.children, item_id, update);
        else if (!item.is_separator && item.id == item_id) update(item);
    }
}
}  // namespace

void CocoaBridge::update_menu_item(HWND hwnd, u16 item_id,
                                   const std::function<void(Win32MenuItem&)>& update) {
    {
        // A bar still waiting for its main-thread update is the newer one.
        std::lock_guard lock(m_menu_bar_mutex);
        if (const auto it = m_menu_bars_pending.find(hwnd); it != m_menu_bars_pending.end())
            update_items(it->second.items, item_id, update);
    }
    vtr_run_on_main_sync(^{
        const auto bar = m_window_menu_bars.find(hwnd);
        if (bar == m_window_menu_bars.end()) return;
        update_items(bar->second.items, item_id, update);
        if (m_menu_target_hwnd.load(std::memory_order_acquire) == hwnd) {
            if (const auto it = m_menu_items_by_id.find(item_id);
                it != m_menu_items_by_id.end() && it->second) {
                NSMenuItem* item = (NSMenuItem*)it->second;
                Win32MenuItem state;
                state.is_checked = [item state] == NSControlStateValueOn;
                state.is_grayed = ![item isEnabled];
                update(state);
                [item setState:state.is_checked ? NSControlStateValueOn : NSControlStateValueOff];
                [item setEnabled:!state.is_grayed];
            }
        }
        publish_menu_bar();
    });
}

void CocoaBridge::check_menu_item(HWND hwnd, u16 item_id, bool checked) {
    update_menu_item(hwnd, item_id, [checked](Win32MenuItem& item) { item.is_checked = checked; });
}

void CocoaBridge::enable_menu_item(HWND hwnd, u16 item_id, bool enabled) {
    update_menu_item(hwnd, item_id, [enabled](Win32MenuItem& item) { item.is_grayed = !enabled; });
}

void CocoaBridge::register_popup_menu(u32 hmenu) {
    vtr_run_on_main_sync(^{
        NSMenu* menu = [[NSMenu alloc] initWithTitle:@""];
        [menu setAutoenablesItems:NO];
        m_submenus_by_handle[hmenu] = (__bridge_retained void*)menu;
        VITREO_TRACE( "[cocoa] register_popup_menu: hmenu=0x%x\n", hmenu);
    });
}

void CocoaBridge::append_menu_item(u32 hmenu, u16 item_id,
                                   const std::string& text, bool is_separator) {
    std::string text_copy = text;
    const HWND target = m_menu_target_hwnd.load(std::memory_order_acquire);
    MessageQueue* queue = m_queue;

    vtr_run_on_main_sync(^{
        // Find the target NSMenu
        NSMenu* targetMenu = nil;
        auto it = m_submenus_by_handle.find(hmenu);
        if (it != m_submenus_by_handle.end() && it->second) {
            targetMenu = (__bridge NSMenu*)it->second;
        }
        if (!targetMenu) {
            VITREO_TRACE( "[cocoa] append_menu_item: hmenu=0x%x not found\n", hmenu);
            return;
        }

        if (is_separator) {
            [targetMenu addItem:[NSMenuItem separatorItem]];
            return;
        }

        if (!vtr_menu_handlers()) {
            vtr_set_menu_handlers([[NSMutableArray alloc] init]);
        }

        // Convert UTF-8 std::string to NSString
        NSString* rawLabel = [NSString stringWithUTF8String:text_copy.c_str()];
        if (!rawLabel) rawLabel = @"(?)";
        NSString* label = strip_win_accelerator(rawLabel);

        // Strip shortcut suffix
        NSRange tabRange = [label rangeOfString:@"\t"];
        if (tabRange.location != NSNotFound) {
            label = [label substringToIndex:tabRange.location];
        } else {
            NSRange spaces = [label rangeOfString:@"   "];
            if (spaces.location != NSNotFound) {
                label = [[label substringToIndex:spaces.location]
                    stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
            }
        }

        VtrMenuItemHandler* handler = [[VtrMenuItemHandler alloc] init];
        handler.targetHwnd = target;
        handler.menuItemId = item_id;
        handler.queue = queue;
        [vtr_menu_handlers() addObject:handler];

        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:label
                                                      action:@selector(menuItemClicked:)
                                               keyEquivalent:@""];
        [item setTarget:handler];
        [item setTag:item_id];
        [item setEnabled:YES];
        [targetMenu addItem:item];

        // Track for CheckMenuItem/EnableMenuItem
        m_menu_items_by_id[item_id] = (__bridge_retained void*)item;

        VITREO_TRACE( "[cocoa] append_menu_item: hmenu=0x%x, id=%u, text=%s\n",
                     hmenu, item_id, text_copy.c_str());
    });
}

} // namespace vitreo::windowing
