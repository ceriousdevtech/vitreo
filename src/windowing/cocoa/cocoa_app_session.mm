// SPDX-License-Identifier: LGPL-2.1-only
/// One AppKit presentation identity for an independently executing guest family.
#import <Cocoa/Cocoa.h>
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "windowing/cocoa/window_presentation.hpp"
#include "windowing/cocoa/dock_session_election.hpp"
#include "windowing/windowing_switches.hpp"
#include "core/base/runtime_shared_switches.hpp"
#include "windowing/cocoa/objc_helpers.h"
#include "ipc/macos_app_identity.hpp"
#include "ipc/hwnd_registry.hpp"
#include <libproc.h>
#include <mach/mach_time.h>
#include <unistd.h>
#include <map>

/// While a popup menu tracks, an activation change would dismiss it.
namespace vitreo::windowing { extern std::atomic<int> g_vtr_popup_menu_tracking; }

namespace {
constexpr NSString* kSessionMessage = @"org.vitreo.presentation.session";
using Member = vitreo::windowing::DockSessionMember;
uint64_t process_birth(pid_t pid) {
    proc_bsdinfo info{};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != sizeof(info))
        return 0;
    return info.pbi_start_tvsec * 1000000ULL + info.pbi_start_tvusec;
}

using vitreo::windowing::Win32MenuBar;
using vitreo::windowing::Win32MenuItem;

/// Win32MenuItem <-> property list, for the distributed notification.
NSArray* encode_menu(const std::vector<Win32MenuItem>& items) {
    NSMutableArray* out = [NSMutableArray arrayWithCapacity:items.size()];
    for (const Win32MenuItem& item : items) {
        const unsigned flags = (item.is_popup ? 1u : 0u) | (item.is_separator ? 2u : 0u) |
                               (item.is_checked ? 4u : 0u) | (item.is_grayed ? 8u : 0u);
        [out addObject:@[@(flags), @(item.id), vitreo::windowing::to_nsstring(item.text) ?: @"",
                         encode_menu(item.children)]];
    }
    return out;
}

std::vector<Win32MenuItem> decode_menu(id value, int depth = 0) {
    std::vector<Win32MenuItem> items;
    if (![value isKindOfClass:[NSArray class]] || depth > 32) return items;
    for (id entry in (NSArray*)value) {
        if (![entry isKindOfClass:[NSArray class]] || [(NSArray*)entry count] != 4) continue;
        id flags_value = entry[0], id_value = entry[1], text = entry[2];
        if (![flags_value isKindOfClass:[NSNumber class]] ||
            ![id_value isKindOfClass:[NSNumber class]] ||
            ![text isKindOfClass:[NSString class]]) continue;
        const unsigned flags = [flags_value unsignedIntValue];
        Win32MenuItem item;
        item.is_popup = flags & 1u;
        item.is_separator = flags & 2u;
        item.is_checked = flags & 4u;
        item.is_grayed = flags & 8u;
        item.id = static_cast<vitreo::u16>([id_value unsignedIntValue]);
        NSData* wide = [text dataUsingEncoding:NSUTF32LittleEndianStringEncoding];
        item.text.assign(static_cast<const wchar_t*>(wide.bytes), wide.length / sizeof(wchar_t));
        item.children = decode_menu(entry[3], depth + 1);
        items.push_back(std::move(item));
    }
    return items;
}

/// How long the round trip of a menu-bar handoff may take (measured: 45 ms).
constexpr NSTimeInterval kHandoffLimit = 0.5;
}

@interface VtrDockSession : NSObject {
@public
    vitreo::windowing::CocoaBridge* bridge;
    std::recursive_mutex bridge_mutex;
    NSString* identity;
    std::string group;  // this process's AppUserModelID group
    NSTimer* timer;
    std::map<pid_t, Member> members;
    uint64_t birth;
    uint64_t active;
    NSTimeInterval joined;
    bool root;
    bool routing;
    bool quitting;
    pid_t before_activation;
    uint64_t before_activation_birth;
    NSTimeInterval activation_time;
    // Menu-bar handoff (CocoaBridge::claim_menu_bar).
    enum class Handoff { none, requested, lent } handoff;
    unsigned handoff_serial;
    uint32_t handoff_hwnd;      // the key window to restore
    pid_t lender;               // owner side: the peer to hand back to
    NSTimeInterval lent_at;
    pid_t menu_peer;            // owner side: whose bar is shown
    bool menu_published;        // member side: the owner has this bar
}
- (void)receive:(NSNotification*)notification;
- (void)willActivate:(NSNotification*)notification;
- (void)publish:(NSString*)kind;
- (void)refresh;
- (void)stop;
- (pid_t)owner;
- (pid_t)target;
- (void)send:(NSString*)kind to:(pid_t)pid info:(NSDictionary*)extra;
- (bool)lending;
- (void)handoffEnded:(unsigned)serial;
- (void)receiveMenu:(NSString*)kind from:(pid_t)pid info:(NSDictionary*)info;
@end

@implementation VtrDockSession
- (void)willActivate:(NSNotification*)notification {
    (void)notification;
    std::lock_guard lock(bridge_mutex);
    if (!bridge || [self owner] != getpid() || [self lending]) return;
    before_activation = [self target];
    before_activation_birth = before_activation ? members.at(before_activation).birth : 0;
    activation_time = [NSDate timeIntervalSinceReferenceDate];
}
- (void)publish:(NSString*)kind {
    std::lock_guard lock(bridge_mutex);
    if (!bridge) return;
    const uint32_t hwnd = bridge->dock_session_target();
    const bool tray = bridge->dock_session_has_tray_target();
    group = bridge->dock_session_group(hwnd);
    members[getpid()] = {birth, active, hwnd, root, tray, group};
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:kSessionMessage object:identity
        userInfo:@{@"kind":kind, @"pid":@(getpid()), @"birth":@(birth),
                   @"active":@(active), @"hwnd":@(hwnd), @"root":@(root), @"tray":@(tray),
                   @"group":[NSString stringWithUTF8String:group.c_str()] ?: @""}
        deliverImmediately:YES];
}
- (void)send:(NSString*)kind to:(pid_t)pid info:(NSDictionary*)extra {
    const auto member = members.find(pid);
    if (member == members.end()) return;
    NSMutableDictionary* info = [NSMutableDictionary dictionaryWithDictionary:@{
        @"kind":kind, @"pid":@(getpid()), @"birth":@(birth), @"target":@(pid),
        @"targetBirth":@(member->second.birth)}];
    if (extra) [info addEntriesFromDictionary:extra];
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:kSessionMessage object:identity userInfo:info
        deliverImmediately:YES];
}
- (bool)lending {
    return lender != 0 && [NSDate timeIntervalSinceReferenceDate] - lent_at < 2 * kHandoffLimit;
}
/// The time for a handoff is up, or it is complete.
- (void)handoffEnded:(unsigned)serial {
    std::lock_guard lock(bridge_mutex);
    if (!bridge || handoff_serial != serial || handoff == Handoff::none) return;
    const bool was_lent = handoff == Handoff::lent;
    if (!was_lent || [NSApp isActive]) {
        handoff = Handoff::none;
        return;
    }
    const pid_t front = [[[NSWorkspace sharedWorkspace] frontmostApplication] processIdentifier];
    if (front == [self owner]) {
        // The owner did not answer; take activation back, once.
        [NSApp activateIgnoringOtherApps:YES];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC),
                       dispatch_get_main_queue(), ^{
            std::lock_guard later(bridge_mutex);
            if (!bridge || handoff_serial != serial || handoff != Handoff::lent) return;
            handoff = Handoff::none;
            if (![NSApp isActive]) bridge->deliver_deferred_deactivation(handoff_hwnd);
        });
        return;
    }
    // The user went to another application meanwhile.
    handoff = Handoff::none;
    bridge->deliver_deferred_deactivation(handoff_hwnd);
}
- (void)receive:(NSNotification*)notification {
    std::lock_guard lock(bridge_mutex);
    if (!bridge) return;
    NSDictionary* info = notification.userInfo;
    const pid_t pid = [info[@"pid"] intValue];
    const uint64_t observed_birth = [info[@"birth"] unsignedLongLongValue];
    if (pid <= 0 || observed_birth == 0 || process_birth(pid) != observed_birth)
        return;
    NSString* kind = info[@"kind"];
    if (vitreo::switches::windowing::dock_session_trace.read_now()) fprintf(stderr, "[dock] recv self=%d from=%d kind=%s root=%d hwnd=%u group=%s\n", getpid(), pid, kind.UTF8String, [info[@"root"] boolValue], [info[@"hwnd"] unsignedIntValue], [info[@"group"] UTF8String] ?: "");
    NSString* sender_group = info[@"group"];
    const std::string observed_group = sender_group ? sender_group.UTF8String : "";
    if ([kind isEqualToString:@"quit"]) {
        // Dock Quit closes the windows of one taskbar group, not the family.
        if (pid != getpid() && members.contains(pid) && observed_group == group) {
            quitting = true;
            bridge->request_guest_quit();
            quitting = false;
        }
        return;
    }
    if ([kind isEqualToString:@"quit-declined"]) {
        if (pid != getpid() && members.contains(pid) && observed_group == group) {
            quitting = true;
            bridge->cancel_guest_quit();
            quitting = false;
        }
        return;
    }
    if ([kind hasPrefix:@"menu-"]) {
        if ([info[@"target"] intValue] != getpid() || !members.contains(pid) ||
            [info[@"targetBirth"] unsignedLongLongValue] != birth ||
            members.at(pid).group != group) return;
        [self receiveMenu:kind from:pid info:info];
        return;
    }
    if ([kind isEqualToString:@"activate"]) {
        if ([info[@"target"] intValue] == getpid() &&
            [info[@"targetBirth"] unsignedLongLongValue] == birth) {
            bridge->activate_dock_session_target();
        }
        return;
    }
    if ([kind isEqualToString:@"leave"]) {
        members.erase(pid);
    } else {
        members[pid] = {observed_birth,
            [info[@"active"] unsignedLongLongValue],
            [info[@"hwnd"] unsignedIntValue], [info[@"root"] boolValue] == YES,
            [info[@"tray"] boolValue] == YES, observed_group};
    }
    if (pid != getpid() && [kind isEqualToString:@"hello"])
        [self publish:@"state"];
    [self refresh];
}
- (void)receiveMenu:(NSString*)kind from:(pid_t)pid info:(NSDictionary*)info {
    using Peer = vitreo::windowing::CocoaBridge::MenuBarPeer;
    const NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
    if ([kind isEqualToString:@"menu-bar"]) {
        // Owner: the active member's bar.
        if ([self owner] != getpid()) return;
        menu_peer = pid;
        bridge->show_peer_menu_bar(Peer{pid, members.at(pid).birth},
                                   [info[@"hwnd"] unsignedIntValue],
                                   Win32MenuBar{decode_menu(info[@"items"])});
    } else if ([kind isEqualToString:@"menu-choice"]) {
        NSString* action = info[@"action"];
        bridge->perform_forwarded_menu_choice([info[@"hwnd"] unsignedIntValue],
                                              static_cast<vitreo::u16>([info[@"item"] unsignedIntValue]),
                                              action.UTF8String);
    } else if ([kind isEqualToString:@"menu-request"]) {
        // Owner: may activation pass through here? Activating a hidden
        // application shows its windows, and one with windows on another
        // Space switches to it.
        if ([self owner] != getpid() || [NSApp isActive] || [NSApp isHidden] ||
            [NSApp modalWindow] != nil || bridge->has_window_on_another_space()) return;
        lender = pid;
        lent_at = now;
        [self send:@"menu-ready" to:pid info:@{@"serial":info[@"serial"] ?: @0}];
    } else if ([kind isEqualToString:@"menu-ready"]) {
        if (handoff != Handoff::requested ||
            [info[@"serial"] unsignedIntValue] != handoff_serial) return;
        NSRunningApplication* owner =
            [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
        // A press that began meanwhile keeps the activation it has.
        if (![NSApp isActive] || !owner || [NSEvent pressedMouseButtons] != 0) {
            handoff = Handoff::none;
            return;
        }
        handoff = Handoff::lent;
        handoff_hwnd = bridge->active_hwnd();
        if (@available(macOS 14.0, *)) [NSApp yieldActivationToApplication:owner];
        if (![owner activateWithOptions:0]) handoff = Handoff::none;
    } else if ([kind isEqualToString:@"menu-return"]) {
        if (handoff == Handoff::lent) [NSApp activateIgnoringOtherApps:YES];
    }
}
- (pid_t)owner {
    return vitreo::windowing::dock_session_group_owner(members, group);
}
- (pid_t)target {
    return vitreo::windowing::dock_session_group_target(members, group);
}
- (void)refresh {
    std::lock_guard lock(bridge_mutex);
    if (!bridge) return;
    std::erase_if(members, [](const auto& entry) {
        return process_birth(entry.first) != entry.second.birth;
    });
    // The process whose menu bar is shown is gone.
    if (menu_peer != 0 && !members.contains(menu_peer)) {
        menu_peer = 0;
        bridge->show_own_menu_bar();
    }
    // Give a newly started child time to hear the existing owner's reply.
    // Crash detection uses OS process birth identity, never heartbeat expiry.
    const bool may_own = root || [NSDate timeIntervalSinceReferenceDate] - joined >= 2;
    const bool owns = may_own && [self owner] == getpid();
    // A full-screen game is the foreground app even when another member owns
    // the group's Dock tile (Game Mode needs a regular app; CocoaBridge::
    // game_presentation_active).
    const bool game = bridge->game_presentation_active();
    const auto policy = owns || game ? NSApplicationActivationPolicyRegular
                                     : NSApplicationActivationPolicyAccessory;
    if ([NSApp activationPolicy] != policy) {
        if (![NSApp setActivationPolicy:policy]) {
            fprintf(stderr, "[vitreo] AppKit refused session Dock ownership change\n");
        } else if (game || policy == NSApplicationActivationPolicyAccessory) {
            fprintf(stderr, "[vitreo] game mode: activation policy %s (owner=%d game=%d)\n",
                    policy == NSApplicationActivationPolicyRegular ? "regular" : "accessory",
                    owns ? 1 : 0, game ? 1 : 0);
        }
    }
}
- (void)stop {
    // Relinquish before notifying the successor, so handoff cannot publish
    // two icons while the retiring guest's host is still waiting on workers.
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:kSessionMessage object:identity
        userInfo:@{@"kind":@"leave", @"pid":@(getpid()), @"birth":@(birth)}
        deliverImmediately:YES];
    [timer invalidate];
    [timer release];
    timer = nil;
    [[NSDistributedNotificationCenter defaultCenter] removeObserver:self];
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}
- (void)dealloc {
    [identity release];
    [super dealloc];
}
@end

namespace vitreo::windowing {

bool CocoaBridge::game_presentation_active() const {
    if (!vitreo::switches::runtime_shared::game_mode.enabled()) return false;
    for (const auto& [hwnd, state] : m_windows) {
        (void)hwnd;
        if (!state.fullscreen || !state.visible || !state.ns_window) continue;
        NSWindow* window = reinterpret_cast<NSWindow*>(state.ns_window);
        for (NSView* view in [[window contentView] subviews]) {
            if ([view isKindOfClass:[VtrMetalView class]]) return true;
        }
    }
    return false;
}

void CocoaBridge::refresh_dock_session_policy() {
    VtrDockSession* session = (VtrDockSession*)m_dock_session.load();
    if (session) [session refresh];
}

HWND CocoaBridge::dock_session_target() const {
    HWND fallback = NULL_HWND;
    const HWND preferred = m_preferred_key_hwnd.load(std::memory_order_acquire);
    for (const auto& [hwnd, state] : m_windows) {
        if (!state.ns_window || !state.visible || state.empty_window_rgn ||
            !guest_rect_intersects_any_monitor(state.frame) ||
            composition_host_defers_to_owned(state)) continue;
        // Owned dialogs may be the current interaction, but tool palettes and
        // hidden helper windows must never be invented by a Dock click.
        const NativeWindowState* identity_state = &state;
        bool peer_dialog = false;
        for (int depth = 0; identity_state->owner && depth < 64; ++depth) {
            const auto owner = m_windows.find(identity_state->owner);
            if (owner == m_windows.end()) {
                VtrDockSession* session = (VtrDockSession*)m_dock_session.load();
                if (state.is_dialog && session) {
                    const auto peer = ipc::hwnd_registry_lookup(identity_state->owner);
                    peer_dialog = peer && session->members.contains(peer->owner_host_pid);
                }
                break;
            }
            identity_state = &owner->second;
        }
        if (!peer_dialog && !presentation_has_taskbar_identity(make_presentation_signals(
                identity_state->guest_style, identity_state->guest_ex_style,
                identity_state->is_dialog, identity_state->client_drawn_frame,
                identity_state->owner != NULL_HWND, false,
                identity_state->fullscreen))) continue;
        if (state.guest_ex_style & (WS_EX::TOOLWINDOW | WS_EX::NOACTIVATE)) continue;
        if (hwnd == preferred) return hwnd;
        if (!fallback || hwnd < fallback) fallback = hwnd;
    }
    return fallback;
}

void CocoaBridge::start_dock_session() {
    if (m_dock_session) return;
    VtrDockSession* session = [VtrDockSession new];
    session->bridge = this;
    session->identity = [[NSString stringWithUTF8String:ipc::macos_app_identity().c_str()] copy];
    session->birth = process_birth(getpid());
    session->root = !macos_session_is_child_process();
    session->joined = [NSDate timeIntervalSinceReferenceDate];
    session->group = dock_session_group(NULL_HWND);
    m_dock_session = session;
    if (vitreo::switches::windowing::dock_session_trace.read_now()) fprintf(stderr, "[dock] join pid=%d birth=%llu root=%d id=%s group=%s\n", getpid(), (unsigned long long)session->birth, session->root, session->identity.UTF8String, session->group.c_str());
    [[NSDistributedNotificationCenter defaultCenter]
        addObserver:session selector:@selector(receive:) name:kSessionMessage
        object:session->identity suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
    [[NSNotificationCenter defaultCenter] addObserver:session
        selector:@selector(willActivate:) name:NSApplicationWillBecomeActiveNotification
        object:NSApp];
    // Process death (including SIGKILL) has no notification. A low-frequency
    // AppKit timer elects a surviving window owner and reannounces membership.
    session->timer = [[NSTimer timerWithTimeInterval:1 repeats:YES block:^(NSTimer*) {
        std::lock_guard lock(session->bridge_mutex);
        if (session->bridge) {
            [session publish:@"state"];
            [session refresh];
        }
    }] retain];
    [[NSRunLoop mainRunLoop] addTimer:session->timer forMode:NSRunLoopCommonModes];
    [session publish:@"hello"];
    [session refresh];
}

void CocoaBridge::stop_dock_session() {
    VtrDockSession* session = (VtrDockSession*)m_dock_session.exchange(nullptr);
    if (!session) return;
    {
        // A callback may be finishing on AppKit. Detach its raw pointer before
        // returning to a destructor; the queued native cleanup owns only the
        // retained observer and cannot touch the destroyed bridge.
        std::lock_guard lock(session->bridge_mutex);
        session->bridge = nullptr;
        session->handoff = decltype(session->handoff)::none;
    }
    // Shutdown may originate on a guest worker while AppKit is waiting for
    // it. Transfer the retained observer to the main queue; never block it.
    if ([NSThread isMainThread]) {
        [session stop];
        [session release];
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            [session stop];
            [session release];
        });
    }
}

bool CocoaBridge::menu_bar_handoff_active() const {
    VtrDockSession* session = (VtrDockSession*)m_dock_session.load();
    if (!session) return false;
    return session->handoff == decltype(session->handoff)::lent || [session lending];
}

bool CocoaBridge::has_window_on_another_space() const {
    // Guest windows only: AppKit's own window behind a notification-area icon
    // is always visible and never on the active Space.
    for (const auto& [hwnd, state] : m_windows) {
        (void)hwnd;
        NSWindow* window = reinterpret_cast<NSWindow*>(state.ns_window);
        if (window && [window isVisible] && ![window isOnActiveSpace]) return true;
    }
    return false;
}

void CocoaBridge::publish_menu_bar() {
    VtrDockSession* session = (VtrDockSession*)m_dock_session.load();
    if (!session || ![NSApp isActive] ||
        [NSApp activationPolicy] != NSApplicationActivationPolicyAccessory) return;
    const pid_t owner = [session owner];
    if (owner == 0 || owner == getpid()) return;
    const HWND hwnd = m_menu_target_hwnd.load(std::memory_order_acquire);
    const auto bar = m_window_menu_bars.find(hwnd);
    [session send:@"menu-bar" to:owner info:@{
        @"hwnd":@(hwnd),
        @"items":bar == m_window_menu_bars.end() ? @[] : encode_menu(bar->second.items)}];
}

void CocoaBridge::claim_menu_bar() {
    VtrDockSession* session = (VtrDockSession*)m_dock_session.load();
    if (!session || ![NSApp isActive] ||
        [NSApp activationPolicy] != NSApplicationActivationPolicyAccessory) return;
    const pid_t owner = [session owner];
    if (owner == 0 || owner == getpid() ||
        session->handoff != decltype(session->handoff)::none) return;
    publish_menu_bar();
    if ([[[NSWorkspace sharedWorkspace] menuBarOwningApplication] processIdentifier] == owner) return;
    // A full-screen Space hides the menu bar, and leaving it would show.
    if (([[NSApp keyWindow] styleMask] & NSWindowStyleMaskFullScreen) != 0) return;
    // The click that activated this window is still held (it may be a drag),
    // or a menu is open: wait for it.
    if ([NSEvent pressedMouseButtons] != 0 ||
        g_vtr_popup_menu_tracking.load(std::memory_order_acquire) != 0) {
        [session retain];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
                       dispatch_get_main_queue(), ^{
            {
                std::lock_guard lock(session->bridge_mutex);
                if (session->bridge) session->bridge->claim_menu_bar();
            }
            [session release];
        });
        return;
    }
    session->handoff = decltype(session->handoff)::requested;
    const unsigned serial = ++session->handoff_serial;
    [session send:@"menu-request" to:owner info:@{@"serial":@(serial)}];
    [session retain];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                 static_cast<int64_t>(kHandoffLimit * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        [session handoffEnded:serial];
        [session release];
    });
}

bool CocoaBridge::return_lent_activation() {
    VtrDockSession* session = (VtrDockSession*)m_dock_session.load();
    if (!session) return false;
    if (session->handoff == decltype(session->handoff)::lent) {
        // The member: activation is back.
        session->handoff = decltype(session->handoff)::none;
        const auto it = m_windows.find(session->handoff_hwnd);
        if (it != m_windows.end() && it->second.ns_window && it->second.visible) {
            [(NSWindow*)it->second.ns_window makeKeyAndOrderFront:nil];
            restack_owned_windows_above(session->handoff_hwnd);
        }
        return true;
    }
    if (![session lending]) return false;
    // The owner: macOS shows this process's menu bar now.
    const pid_t peer = session->lender;
    NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:peer];
    if (app) {
        if (@available(macOS 14.0, *)) [NSApp yieldActivationToApplication:app];
        [session send:@"menu-return" to:peer info:nil];
    }
    return true;
}

void CocoaBridge::finish_lent_activation() {
    VtrDockSession* session = (VtrDockSession*)m_dock_session.load();
    if (session) session->lender = 0;
}

void CocoaBridge::deliver_deferred_deactivation(HWND hwnd) {
    on_app_did_resign_active();
    on_native_window_resigned_key(hwnd);
}

void CocoaBridge::publish_dock_session(bool became_key) {
    VtrDockSession* session = (VtrDockSession*)m_dock_session.load();
    if (!session) return;
    if (became_key) {
        session->active = mach_absolute_time();
        const NSEventType event = NSApp.currentEvent.type;
        if (event == NSEventTypeLeftMouseDown || event == NSEventTypeRightMouseDown ||
            event == NSEventTypeOtherMouseDown || event == NSEventTypeKeyDown)
            session->before_activation = 0;
    }
    [session publish:@"state"];
}

bool CocoaBridge::route_dock_session() {
    VtrDockSession* session = (VtrDockSession*)m_dock_session.load();
    if (!session) return false;
    if (session->routing) return false;
    [session refresh];
    if ([session owner] != getpid()) return false;
    pid_t target = [session target];
    // AppKit may key an owner's old local window before delivering its Dock
    // reopen delegate. Preserve the process that was current immediately
    // before that activation; a real local mouse/key interaction clears it.
    if (session->before_activation &&
        [NSDate timeIntervalSinceReferenceDate] - session->activation_time < 1 &&
        session->members.contains(session->before_activation) &&
        session->members.at(session->before_activation).birth == session->before_activation_birth)
        target = session->before_activation;
    session->before_activation = 0;
    if (!target) return false;
    if (target == getpid()) {
        // Local activation follows the same target rule as a remote request.
        // Do not recurse from applicationDidBecomeActive.
        session->routing = true;
        activate_dock_session_target();
        session->routing = false;
        return true;
    }
    NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:target];
    if (!app || app.terminated) return false;
    if (@available(macOS 14.0, *)) [NSApp yieldActivationToApplication:app];
    // Activation is asynchronous and AppKit may decline this particular
    // request. Still deliver the user's reopen to its owning process: it
    // restores the selected window and makes its own activation request.
    (void)[app activateWithOptions:0];
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:kSessionMessage object:session->identity
        userInfo:@{@"kind":@"activate", @"pid":@(getpid()),
                   @"birth":@(session->birth), @"target":@(target),
                   @"targetBirth":@(session->members.at(target).birth)}
        deliverImmediately:YES];
    return true;
}

void CocoaBridge::activate_dock_session_target() {
    const HWND hwnd = dock_session_target();
    const auto found = m_windows.find(hwnd);
    if (found == m_windows.end()) {
        if (m_notify_icon_reopen_target) {
            if (const auto key = m_notify_icon_reopen_target())
                report_notify_icon_input(*key, NotifyIconInput::Activate);
        }
        return;
    }
    NSWindow* window = (__bridge NSWindow*)found->second.ns_window;
    [NSApp unhide:nil];
    [NSApp activateIgnoringOtherApps:YES];
    if ([window isMiniaturized]) [window deminiaturize:nil];
    [window makeKeyAndOrderFront:nil];
    restack_owned_windows_above(hwnd);
}

std::string CocoaBridge::dock_session_group(HWND hwnd) const {
    return m_app_user_model_id_resolver ? m_app_user_model_id_resolver(hwnd) : std::string{};
}

void CocoaBridge::set_app_user_model_id_resolver(std::function<std::string(HWND)> resolver) {
    m_app_user_model_id_resolver = std::move(resolver);
}

bool CocoaBridge::dock_session_has_tray_target() const {
    return m_notify_icon_reopen_target && m_notify_icon_reopen_target().has_value();
}

void CocoaBridge::broadcast_dock_session_quit() {
    VtrDockSession* session = (VtrDockSession*)m_dock_session.load();
    if (!session) return;
    if (!session->quitting) [session publish:@"quit"];
}

std::vector<GuestQuit::Window> CocoaBridge::quit_windows() const {
    std::vector<GuestQuit::Window> windows;
    for (const auto& [hwnd, state] : m_windows) {
        if (!state.ns_window || !state.visible || state.empty_window_rgn ||
            (state.guest_style & WS::CHILD) ||
            (state.guest_ex_style & (WS_EX::TOOLWINDOW | WS_EX::NOACTIVATE)) ||
            !guest_rect_intersects_any_monitor(state.frame) ||
            composition_host_defers_to_owned(state)) continue;
        windows.push_back({hwnd, !state.disabled});
    }
    std::sort(windows.begin(), windows.end(),
              [](const auto& a, const auto& b) { return a.hwnd < b.hwnd; });
    return windows;
}

bool CocoaBridge::quit_window_visible() const {
    __block bool visible = false;
    vtr_run_on_main_sync(^{
        visible = !quit_windows().empty() || [NSApp modalWindow] != nil;
    });
    return visible;
}

void CocoaBridge::start_guest_quit() {
    m_guest_quit.begin(continuous_tick_count_ms(), quit_windows());
    if (!m_guest_quit_timer) {
        CocoaBridge* self = this;
        NSTimer* timer = [NSTimer timerWithTimeInterval:0.1 repeats:YES block:^(NSTimer*) {
            self->tick_guest_quit();
        }];
        m_guest_quit_timer = (void*)[timer retain];
        [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
    }
    tick_guest_quit();
}

void CocoaBridge::cancel_guest_quit() {
    m_guest_quit.cancel();
    if (!m_guest_quit_timer) return;
    NSTimer* timer = (NSTimer*)m_guest_quit_timer;
    m_guest_quit_timer = nullptr;
    [timer invalidate];
    [timer release];
}

void CocoaBridge::tick_guest_quit() {
    if (shutting_down() || !m_queue) return cancel_guest_quit();
    VtrDockSession* session = (VtrDockSession*)m_dock_session.load();
    GuestQuit::Input in;
    in.now_ms = continuous_tick_count_ms();
    in.windows = quit_windows();
    in.native_prompt = [NSApp modalWindow] != nil;
    if (session) {
        for (const auto& [pid, member] : session->members) {
            if (pid != getpid() && member.group == session->group && member.hwnd != 0)
                in.peer_has_window = true;
        }
    }
    const GuestQuit::Output out = m_guest_quit.tick(in);
    for (const HWND hwnd : out.close) {
        MSG msg{};
        msg.hwnd = hwnd;
        msg.message = WM::CLOSE;
        m_queue->post(msg);
    }
    if (out.declined) {
        std::fprintf(stderr, "[cocoa] quit declined pid=%d: a window stayed open\n",
                     static_cast<int>(::getpid()));
        if (session) [session publish:@"quit-declined"];
    }
    if (out.end_session && m_guest_session_end) m_guest_session_end();
    if (!m_guest_quit.active()) cancel_guest_quit();
}

} // namespace vitreo::windowing

void vtr_forward_menu_choice(pid_t pid, uint64_t birth, vitreo::windowing::HWND hwnd,
                             uint16_t item_id, SEL action) {
    NSString* identity =
        [NSString stringWithUTF8String:vitreo::ipc::macos_app_identity().c_str()];
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:kSessionMessage object:identity
        userInfo:@{@"kind":@"menu-choice", @"pid":@(getpid()), @"birth":@(process_birth(getpid())),
                   @"target":@(pid), @"targetBirth":@(birth), @"hwnd":@(hwnd),
                   @"item":@(item_id), @"action":action ? NSStringFromSelector(action) : @""}
        deliverImmediately:YES];
}
