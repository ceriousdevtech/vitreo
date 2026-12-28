// SPDX-License-Identifier: LGPL-2.1-only

/// @file window_publication.cpp
/// @brief See window_publication.hpp.

#include "winapi/user32/windows/window_publication.hpp"

#include "ipc/hwnd_registry.hpp"
#include "platform/macos/guest_app_bundle.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "windowing/contracts/pointer_state.hpp"

#include <mutex>
#include <utility>

namespace vitreo::winapi::inline user32 {

namespace {
std::mutex g_resolver_mutex;
std::function<u32(const windowing::WindowData&)> g_class_atom_resolver;
const void* g_resolver_owner = nullptr;
}  // namespace

void set_window_class_atom_resolver(const void* owner,
                                    std::function<u32(const windowing::WindowData&)> resolver) {
    const std::lock_guard lock(g_resolver_mutex);
    g_class_atom_resolver = std::move(resolver);
    g_resolver_owner = owner;
}

void clear_window_class_atom_resolver(const void* owner) {
    const std::lock_guard lock(g_resolver_mutex);
    if (g_resolver_owner != owner) return;
    g_class_atom_resolver = nullptr;
    g_resolver_owner = nullptr;
}

void publish_window_attributes(const windowing::HwndManager& hwnd_mgr, windowing::HWND hwnd) {
    const windowing::WindowData* win = hwnd_mgr.find(hwnd);
    if (win == nullptr || win->is_message_only) return;

    // A child's rect is relative to its parent's client area; walk up to
    // screen coordinates the way GetWindowRect does.
    i32 dx = 0, dy = 0;
    windowing::HWND parent = win->parent;
    while (parent != windowing::HWND_DESKTOP && parent != windowing::NULL_HWND &&
           parent != windowing::HWND_MESSAGE) {
        const windowing::WindowData* p = hwnd_mgr.find(parent);
        if (p == nullptr) break;
        dx += p->rect.left + p->client_offset.x;
        dy += p->rect.top + p->client_offset.y;
        parent = p->parent;
    }

    ipc::HwndRegistryAttributes a;
    a.style = win->style;
    a.ex_style = win->ex_style;
    a.left = win->rect.left + dx;
    a.top = win->rect.top + dy;
    a.right = win->rect.right + dx;
    a.bottom = win->rect.bottom + dy;
    const bool has_normal = win->normal_rect.right != win->normal_rect.left ||
                            win->normal_rect.bottom != win->normal_rect.top;
    const windowing::Rect& normal = (win->minimized || win->maximized) && has_normal
                                        ? win->normal_rect
                                        : win->rect;
    a.normal_left = normal.left;
    a.normal_top = normal.top;
    a.normal_right = normal.right;
    a.normal_bottom = normal.bottom;
    a.client_x = win->client_offset.x;
    a.client_y = win->client_offset.y;
    a.hinstance = win->hinstance;
    a.ctrl_id = win->ctrl_id;
    a.class_style = win->class_style;
    a.user_data = win->user_data;
    {
        const std::lock_guard lock(g_resolver_mutex);
        if (g_class_atom_resolver) a.class_atom = g_class_atom_resolver(*win);
    }
    a.enabled = win->enabled;
    a.minimized = win->minimized;
    a.maximized = win->maximized;
    a.unicode = win->unicode;
    a.game = platform::guest_is_game();
    // Another thread may change the pointer's state meanwhile. It stores the flag
    // (tell_pointer_hidden) before it writes the attribute, so reading the flag
    // again after the write makes sure that the newest state is written last.
    for (bool again = false;; again = true) {
        a.pointer_hidden = windowing::pointer_told_hidden();
        ipc::hwnd_registry_set_attributes(static_cast<u32>(hwnd), a);
        if (again) ipc::hwnd_registry_scene_changed();
        if (windowing::pointer_told_hidden() == a.pointer_hidden) break;
    }
}

}  // namespace vitreo::winapi::user32
