/// @file cocoa_frame_generation.mm
/// @brief View > Frame Generation. The choice takes effect at once and is
///        remembered for later launches of the same program
///        (`frame_generation:program.exe=1` in ~/.vitreo/preferences; 0 or no
///        line: off).
///
/// Built without ARC, as the rest of src/windowing/cocoa.

#import <Cocoa/Cocoa.h>

#include "windowing/cocoa/cocoa_frame_generation.h"
#include "windowing/cocoa/user_preferences.hpp"
#include "graphics/common/frame_generation.hpp"

namespace {

constexpr const char* kPreference = "frame_generation";

}  // namespace

@interface VtrFrameGenerationController : NSObject
+ (instancetype)shared;
- (void)toggle:(id)sender;
@end

@implementation VtrFrameGenerationController
+ (instancetype)shared {
    static VtrFrameGenerationController* controller = nil;
    if (controller == nil) controller = [[VtrFrameGenerationController alloc] init];
    return controller;
}

- (void)toggle:(id)sender {
    (void)sender;
    const bool on = !vitreo::graphics::frame_generation();
    vitreo::graphics::set_frame_generation(on);
    vitreo::windowing::set_program_preference(kPreference, on ? "1" : "0");
}

- (BOOL)validateMenuItem:(NSMenuItem*)item {
    item.state = vitreo::graphics::frame_generation() ? NSControlStateValueOn : NSControlStateValueOff;
    return YES;
}
@end

void vtr_frame_generation_load() {
    static bool loaded = false;
    if (loaded) return;
    loaded = true;
    vitreo::graphics::set_frame_generation(vitreo::windowing::program_preference(kPreference) == "1");
}

void vtr_frame_generation_add_menu_item(void* view_menu) {
    NSMenu* menu = (__bridge NSMenu*)view_menu;
    if (menu == nil) return;
    if (@available(macOS 14.0, *)) {
        VtrFrameGenerationController* controller = [VtrFrameGenerationController shared];
        if ([menu indexOfItemWithTarget:controller andAction:@selector(toggle:)] >= 0) return;
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:@"Frame Generation"
                                                      action:@selector(toggle:)
                                               keyEquivalent:@""];
        item.target = controller;
        [menu insertItem:item atIndex:0];
        [item release];
    }
}
