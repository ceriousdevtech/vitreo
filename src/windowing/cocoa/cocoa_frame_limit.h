#pragma once

/// @file cocoa_frame_limit.h
/// @brief View > Frame Rate Limit: the user's limit on a program's frames per
///        second (graphics/common/frame_limit.hpp). Main thread only.

/// Put the remembered limit in force; the first call only. VITREO_FRAME_RATE_LIMIT
/// (frames per second, 0 = none) overrides it for one launch.
void vtr_frame_limit_load();

/// Add the menu to @p view_menu (an NSMenu*) unless it has it.
void vtr_frame_limit_add_menu_item(void* view_menu);
