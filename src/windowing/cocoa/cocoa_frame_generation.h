#pragma once

/// @file cocoa_frame_generation.h
/// @brief View > Frame Generation: the user's switch for pictures made between
///        a program's frames (graphics/common/frame_generation.hpp). Main
///        thread only.

/// Put the choice remembered for this program in force; the first call only.
void vtr_frame_generation_load();

/// Add the item to @p view_menu (an NSMenu*) unless it has it, or macOS cannot
/// do it (before 14).
void vtr_frame_generation_add_menu_item(void* view_menu);
