// SPDX-License-Identifier: LGPL-2.1-only
/// @file window_activity.cpp
/// @brief Learn "Quality of Service" window classification over the capsule's
///        process and window registries.

#include "ipc/window_activity.hpp"

#include "ipc/hwnd_registry.hpp"
#include "ipc/process_registry.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <unordered_map>

namespace vitreo::ipc {

namespace {
constexpr u32 kHwndMessage = 0xFFFFFFFDu;  // winuser.h HWND_MESSAGE, (HWND)-3
}

WindowActivity classify_window_activity(
    u32 pid, bool audible, const std::vector<ActivityProcess>& processes,
    const std::vector<ActivityWindow>& windows) {
    if (audible) return WindowActivity::High;

    const auto focused = std::find_if(
        windows.begin(), windows.end(),
        [](const ActivityWindow& w) { return w.focused; });
    const auto covered = [&](const ActivityWindow& w) {
        return focused != windows.end() && focused->visible &&
               !focused->minimized && focused->left <= w.left &&
               focused->top <= w.top && focused->right >= w.right &&
               focused->bottom >= w.bottom;
    };
    const auto parent_of = [&](u32 id) -> u32 {
        for (const ActivityProcess& p : processes) {
            if (p.pid == id) return p.parent_pid;
        }
        return 0;
    };

    WindowActivity nearest = WindowActivity::Unclassified;
    u32 id = pid;
    // IDs are reused after a process ends, so a stale parent link can close a
    // loop: no chain is longer than the process list.
    for (usize depth = 0; id != 0 && depth <= processes.size(); ++depth) {
        if (focused != windows.end() && focused->owner_pid == id) {
            return WindowActivity::High;
        }
        if (nearest == WindowActivity::Unclassified) {
            for (const ActivityWindow& w : windows) {
                if (w.owner_pid != id) continue;
                if (w.visible && !w.minimized && !covered(w)) {
                    nearest = WindowActivity::Medium;
                    break;
                }
                nearest = WindowActivity::Low;
            }
        }
        id = parent_of(id);
    }
    // Nothing in focus: there is no window to put the others behind.
    if (focused == windows.end()) return WindowActivity::Unclassified;
    if (nearest == WindowActivity::Low && focused->game) {
        u32 starter = parent_of(focused->owner_pid);
        for (usize depth = 0; starter != 0 && depth <= processes.size();
             ++depth, starter = parent_of(starter)) {
            if (starter == pid) return WindowActivity::Low;
        }
        return WindowActivity::Background;
    }
    return nearest;
}

bool owns_focused_game(u32 pid, const std::vector<ActivityWindow>& windows) {
    return std::any_of(windows.begin(), windows.end(),
                       [pid](const ActivityWindow& w) {
                           return w.focused && w.game && w.owner_pid == pid;
                       });
}

bool behind_focused_game(u32 pid, WindowActivity activity,
                         const std::vector<ActivityWindow>& windows) {
    return activity != WindowActivity::High &&
           std::any_of(windows.begin(), windows.end(), [pid](const ActivityWindow& w) {
               return w.focused && w.game && w.owner_pid != pid;
           });
}

bool draws_for_nobody(WindowActivity activity, const std::vector<ActivityWindow>& windows) {
    return activity == WindowActivity::Background &&
           std::any_of(windows.begin(), windows.end(), [](const ActivityWindow& w) {
               return w.focused && w.game && w.pointer_hidden;
           });
}

bool shows_window(u32 pid, const std::vector<ActivityWindow>& windows) {
    return std::any_of(windows.begin(), windows.end(), [pid](const ActivityWindow& w) {
        return w.owner_pid == pid && w.visible;
    });
}

std::vector<u32> work_for_the_same_window(u32 pid, const std::vector<ActivityProcess>& processes,
                                          const std::vector<ActivityWindow>& windows) {
    const auto parent_of = [&](u32 id) -> u32 {
        for (const ActivityProcess& p : processes) {
            if (p.pid == id) return p.parent_pid;
        }
        return 0;
    };
    // The process itself or the nearest above it that owns a window.
    const auto window_owner = [&](u32 id) -> u32 {
        for (usize depth = 0; id != 0 && depth <= processes.size(); ++depth, id = parent_of(id)) {
            if (std::any_of(windows.begin(), windows.end(),
                            [id](const ActivityWindow& w) { return w.owner_pid == id; })) {
                return id;
            }
        }
        return 0;
    };
    std::vector<u32> others;
    const u32 owner = window_owner(pid);
    if (owner == 0) return others;
    for (const ActivityProcess& p : processes) {
        if (p.pid != pid && window_owner(p.pid) == owner) others.push_back(p.pid);
    }
    return others;
}

WindowStanding current_window_standing(bool audible) {
    const char* scope = std::getenv("VITREO_IPC_SCOPE");
    if (scope == nullptr || scope[0] == '\0') return {};

    std::vector<ActivityProcess> processes;
    std::unordered_map<u32, u32> by_host;
    for (const ProcessSnapshotEntry& p : list_processes(scope)) {
        processes.push_back({p.pid, p.parent_pid});
        by_host.emplace(p.host_pid, p.pid);
    }
    const std::optional<u32> foreground = hwnd_registry_foreground();
    const std::vector<HwndRegistryEntry> entries = hwnd_registry_enumerate();
    std::vector<ActivityWindow> windows;
    for (const HwndRegistryEntry& e : entries) {
        // Learn "Message-Only Windows": never visible, no z-order, not
        // enumerated. Owning one does not make a process windowed.
        if (e.parent_hwnd == kHwndMessage) continue;
        // A child window's parent is another published window; a top-level
        // window's is the desktop, which nobody publishes.
        const bool child = std::any_of(
            entries.begin(), entries.end(), [&](const HwndRegistryEntry& o) {
                return o.hwnd == e.parent_hwnd;
            });
        const auto owner = by_host.find(e.owner_host_pid);
        if (child || owner == by_host.end()) continue;
        ActivityWindow w;
        w.owner_pid = owner->second;
        w.visible = e.visible;
        w.focused = foreground == e.hwnd;
        if (const auto a = hwnd_registry_attributes(e.hwnd)) {
            w.minimized = a->minimized;
            w.left = a->left;
            w.top = a->top;
            w.right = a->right;
            w.bottom = a->bottom;
            w.game = a->game;
            w.pointer_hidden = a->pointer_hidden;
        }
        windows.push_back(w);
    }
    const u32 self = guest_process_id();
    const WindowActivity activity =
        classify_window_activity(self, audible, processes, windows);
    WindowStanding standing{activity, owns_focused_game(self, windows),
                            behind_focused_game(self, activity, windows),
                            draws_for_nobody(activity, windows), shows_window(self, windows), {}};
    if (standing.draws_for_nobody) {
        const std::vector<u32> relatives = work_for_the_same_window(self, processes, windows);
        for (const auto& [host, guest] : by_host) {
            if (std::find(relatives.begin(), relatives.end(), guest) != relatives.end()) {
                standing.relatives.push_back(host);
            }
        }
    }
    return standing;
}

} // namespace vitreo::ipc
