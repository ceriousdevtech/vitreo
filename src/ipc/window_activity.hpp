// SPDX-License-Identifier: LGPL-2.1-only
/// @file window_activity.hpp
/// @brief The Quality of Service level Windows derives from a process's
///        windows and sound.
///
/// Learn "Quality of Service", classification table: processes that are
/// playing audio are High; "Processes which directly own a window (or are
/// descendants of window owning processes) are assigned a QoS level according
/// to their visibility and focus state": In Focus High, Visible Medium,
/// Minimized or Fully Occluded Low. A process with neither is a background
/// service or is left to the scheduler's heuristics.

#pragma once

#include <vitreo/common.hpp>

#include <vector>

namespace vitreo::ipc {

enum class WindowActivity : u8 {
    Unclassified, ///< No window here or in any ancestor, and no sound.
    High,         ///< In focus (or a descendant of the focused one), or audible.
    Medium,       ///< Visible, not in focus.
    Low,          ///< Hidden, minimized or fully covered by the focused window.
    Background,   ///< Low, while the window in focus is a game's.
};

/// One top-level window, as its owner published it.
struct ActivityWindow {
    u32 owner_pid{0}; ///< Windows process ID.
    bool visible{false};
    bool minimized{false};
    bool focused{false};
    i32 left{0}, top{0}, right{0}, bottom{0};
    bool game{false}; ///< Its owner is a game (HwndRegistryAttributes::game).
    /// Its owner hides the pointer (HwndRegistryAttributes::pointer_hidden).
    bool pointer_hidden{false};
};

struct ActivityProcess {
    u32 pid{0};        ///< Windows process ID.
    u32 parent_pid{0}; ///< 0 = none.
};

/// The table above for process @p pid. The nearest process, starting with
/// @p pid itself and going up its parents, that owns a top-level window
/// decides; a process below the focused window's owner is High whatever
/// windows it owns itself, since it may be doing that window's work.
///
/// Background follows macOS, not Windows: Game Mode gives the game in front
/// the processor ahead of everything else, but only in native full screen. A
/// page nobody can see otherwise goes on redrawing on cores the game needs, so
/// its vertical blanks come seldom and its urgent threads make room too. It
/// runs at the level of Low all the same, or it could starve. A process the
/// game was started by (its store, its launcher) stays Low: the game waits for
/// its answers.
[[nodiscard]] WindowActivity classify_window_activity(
    u32 pid, bool audible, const std::vector<ActivityProcess>& processes,
    const std::vector<ActivityWindow>& windows);

/// The window in focus belongs to process @p pid itself, and it is a game.
[[nodiscard]] bool owns_focused_game(u32 pid,
                                     const std::vector<ActivityWindow>& windows);

/// The window in focus is a game's, and process @p pid with the activity
/// @p activity does no work for it: neither its owner nor below it, and not
/// heard.
[[nodiscard]] bool behind_focused_game(u32 pid, WindowActivity activity,
                                       const std::vector<ActivityWindow>& windows);

/// Nobody waits for what a process with the activity @p activity draws: it is
/// Background, and the game in focus hides the pointer. A game that shows it
/// may have an overlay open that a process behind it draws.
[[nodiscard]] bool draws_for_nobody(WindowActivity activity,
                                    const std::vector<ActivityWindow>& windows);

/// Process @p pid has a window of its own on the desktop, covered or not. One
/// that has none is a helper (a page's renderer, a crash reporter).
[[nodiscard]] bool shows_window(u32 pid, const std::vector<ActivityWindow>& windows);

/// The other processes for which the same process as for @p pid is the nearest
/// going up that owns a window, that one included. Empty when none does. A
/// browser draws a page, plays its sound and talks to the network in processes
/// of their own. A game its store started has windows of its own.
[[nodiscard]] std::vector<u32> work_for_the_same_window(
    u32 pid, const std::vector<ActivityProcess>& processes,
    const std::vector<ActivityWindow>& windows);

struct WindowStanding {
    WindowActivity activity{WindowActivity::Unclassified};
    bool front_game{false};       ///< owns_focused_game
    bool behind_game{false};      ///< behind_focused_game
    bool draws_for_nobody{false}; ///< draws_for_nobody
    bool shows_window{false};     ///< shows_window
    /// Host pids of work_for_the_same_window, when draws_for_nobody.
    std::vector<u32> relatives;
};

/// classify_window_activity and owns_focused_game for this process, from the
/// capsule's process and window registries. Unclassified outside a capsule.
[[nodiscard]] WindowStanding current_window_standing(bool audible);
[[nodiscard]] inline WindowActivity current_window_activity(bool audible) {
    return current_window_standing(audible).activity;
}

} // namespace vitreo::ipc
