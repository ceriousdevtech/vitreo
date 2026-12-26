/// @file cocoa_frame_limit.mm
/// @brief View > Frame Rate Limit. The choice takes effect at once and is
///        remembered for later launches (`frame_rate_limit=N` in
///        ~/.vitreo/preferences; 0 or no line: no limit).
///
/// Built without ARC, as the rest of src/windowing/cocoa.

#import <Cocoa/Cocoa.h>

#include "windowing/cocoa/cocoa_frame_limit.h"
#include "windowing/cocoa/user_preferences.hpp"
#include "windowing/windowing_switches.hpp"
#include "graphics/common/frame_limit.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>

namespace {

constexpr const char* kPreference = "frame_rate_limit";
constexpr int kChoices[] = {0, 30, 40, 50, 60, 65, 75, 90, 120};

unsigned parse_limit(const std::string& text) {
    const long value = std::strtol(text.c_str(), nullptr, 10);
    return static_cast<unsigned>(std::clamp(value, 0L, 1000L));
}

}  // namespace

@interface VtrFrameLimitController : NSObject
+ (instancetype)shared;
- (void)choose:(id)sender;
@end

@implementation VtrFrameLimitController
+ (instancetype)shared {
    static VtrFrameLimitController* controller = nil;
    if (controller == nil) controller = [[VtrFrameLimitController alloc] init];
    return controller;
}

- (void)choose:(id)sender {
    const auto limit = static_cast<unsigned>([(NSMenuItem*)sender tag]);
    vitreo::graphics::set_frame_rate_limit(limit);
    vitreo::windowing::set_preference(kPreference, std::to_string(limit));
}

- (BOOL)validateMenuItem:(NSMenuItem*)item {
    const auto limit = static_cast<NSInteger>(vitreo::graphics::frame_rate_limit());
    item.state = item.tag == limit ? NSControlStateValueOn : NSControlStateValueOff;
    return YES;
}
@end

void vtr_frame_limit_load() {
    static bool loaded = false;
    if (loaded) return;
    loaded = true;
    const char* env = vitreo::switches::windowing::frame_rate_limit.read_now();
    vitreo::graphics::set_frame_rate_limit(parse_limit(
        env != nullptr && *env ? env : vitreo::windowing::preference(kPreference)));
}

void vtr_frame_limit_add_menu_item(void* view_menu) {
    NSMenu* menu = (__bridge NSMenu*)view_menu;
    if (menu == nil) return;
    VtrFrameLimitController* controller = [VtrFrameLimitController shared];
    for (NSMenuItem* item in [menu itemArray]) {
        if (item.submenu != nil && item.submenu.itemArray.count > 0 &&
            item.submenu.itemArray[0].target == controller) {
            return;
        }
    }
    NSMenu* submenu = [[NSMenu alloc] initWithTitle:@"Frame Rate Limit"];
    for (const int limit : kChoices) {
        NSString* title = limit == 0 ? @"Off"
                                     : [NSString stringWithFormat:@"%d FPS", limit];
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title
                                                      action:@selector(choose:)
                                               keyEquivalent:@""];
        item.target = controller;
        item.tag = limit;
        [submenu addItem:item];
        [item release];
    }
    NSMenuItem* parent = [[NSMenuItem alloc] initWithTitle:@"Frame Rate Limit"
                                                    action:nil
                                             keyEquivalent:@""];
    parent.submenu = submenu;
    [submenu release];
    [menu insertItem:parent atIndex:0];
    [parent release];
}
