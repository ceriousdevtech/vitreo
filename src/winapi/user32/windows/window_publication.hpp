// SPDX-License-Identifier: LGPL-2.1-only

/// @file window_publication.hpp
/// @brief Publishing a window's USER state for the capsule's other processes.
///
/// On Windows the state behind GetWindowText, GetClassName, GetWindowLong
/// (style, extended style, instance, ID), GetWindowRect, GetWindowInfo and
/// GetWindowPlacement lives in the window manager, so any process can ask
/// about any window (cross_process_find_window_probe). Each Vitreo guest
/// process owns its windows' model, so the owner publishes that state to the
/// capsule registry and a peer answers from the published copy.
#pragma once

#include "vitreo/types.hpp"

#include <functional>
#include "windowing/model/window_types.hpp"

namespace vitreo::windowing {
class HwndManager;
}

namespace vitreo::winapi::inline user32 {

/// Publish @p hwnd's current attributes (style, extended style, screen
/// rectangle, restored rectangle, client origin, instance, ID, enabled /
/// minimized / maximized). Call after anything that changes them. No-op for a
/// window this process does not own or outside a capsule scope.
void publish_window_attributes(const windowing::HwndManager& hwnd_mgr, windowing::HWND hwnd);

/// How the publisher learns a window's class atom (the class table belongs to
/// User32ExtManager). @p owner identifies who installed it, so that owner can
/// withdraw it before it is destroyed.
void set_window_class_atom_resolver(const void* owner,
                                    std::function<u32(const windowing::WindowData&)> resolver);
/// Remove the resolver if @p owner installed the current one.
void clear_window_class_atom_resolver(const void* owner);

}  // namespace vitreo::winapi::user32
