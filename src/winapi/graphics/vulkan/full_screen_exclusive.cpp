// SPDX-License-Identifier: LGPL-2.1-only
/// @file full_screen_exclusive.cpp
/// @brief VK_EXT_full_screen_exclusive: exclusive full-screen access of a
///        swapchain, through the display-mode owner DXGI, D3D9 and
///        DirectDraw exclusive modes share (user32's virtual display mode,
///        hosted as a macOS Space).
///
/// Sources: the Vulkan reference pages of the extension, its commands and
/// VkFullScreenExclusiveEXT; valid usage from the registry's validusage.json.
/// The pages leave to the implementation what happens to the display mode.
/// Here a swapchain whose extent is a mode of the display switches to that
/// mode, as a DXGI chain that may switch modes does; one of any other size
/// cannot be scanned out and gets VK_ERROR_INITIALIZATION_FAILED. Not
/// measured on a Windows driver.
#include "winapi/graphics/vulkan/vulkan.hpp"
#include "winapi/graphics/vulkan/full_screen_info.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/refusal_log.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>

namespace vitreo::winapi::inline vulkan {
namespace {
namespace layout = vulkan_instance_layout;

/// The registry's owner is a DXGI chain's guest address or a swapchain
/// handle; the top bit, which no guest address has, keeps them apart.
constexpr GuestAddr owner_token(u64 swapchain) { return static_cast<GuestAddr>(swapchain | (u64{1} << 63)); }

u64 swapchain_arg(Marshaler& m) {
    return m.cpu_is_64bit() ? m.arg(1) : u64{m.arg32(1)} | (u64{m.arg32(2)} << 32);
}

class Transition {
public:
    explicit Transition(dxgi::ExclusiveRegistry& registry) : m_registry(registry) { ++m_registry.transition; }
    ~Transition() { --m_registry.transition; }
    Transition(const Transition&) = delete;
    Transition& operator=(const Transition&) = delete;

private:
    dxgi::ExclusiveRegistry& m_registry;
};
/// The rule that kept vkAcquireFullScreenExclusiveModeEXT from taking the
/// display: the application sees one generic error and stays windowed.
void acquire_refused(int line) {
    if (log_refusal()) {
        std::fprintf(stderr, "[vulkan] vkAcquireFullScreenExclusiveModeEXT refused by full_screen_exclusive.cpp:%d\n",
                     line);
    }
}
}  // namespace

bool VulkanManager::full_screen_available() const {
    return wsi_available() && m_exclusive_registry && m_exclusive_display && m_exclusive_services.enter_exclusive &&
           m_exclusive_services.leave_exclusive && m_exclusive_services.host_fullscreen &&
           m_exclusive_services.window_rect && m_exclusive_services.application_active;
}

void VulkanManager::impl_vkGetPhysicalDeviceSurfacePresentModes2EXT(Marshaler& m) {
    m.set_return(layout::validation_failed);
    const auto query = surface_info2(m, 1);
    const auto count = m.arg_ptr(2);
    if (!query || !count || !wsi_available()) return;
    // The modes do not depend on the full-screen structures.
    if (const auto surface = surface_for_device(query->surface, m.arg_ptr(0))) {
        write_surface_values(m, *surface, count, m.arg_ptr(3), false);
    }
}

void VulkanManager::impl_vkGetDeviceGroupSurfacePresentModes2EXT(Marshaler& m) {
    m.set_return(layout::validation_failed);
    const auto query = surface_info2(m, 1);
    const auto out = m.arg_ptr(2);
    if (!query || !out || !wsi_available()) return;
    GuestAddr physical = 0;
    {
        std::shared_lock lock(m_queue_mutex);
        const auto it = m_devices.find(m.arg_ptr(0));
        if (it == m_devices.end() || !it->second.full_screen_enabled) return;
        physical = static_cast<GuestAddr>(it->second.physical_device);
    }
    const auto surface = surface_for_device(query->surface, physical);
    if (!surface) return;
    if (surface->window_lifetime.expired() || !m_client_size(surface->hwnd)) {
        m.set_return(layout::surface_lost);
        return;
    }
    if (m.write_u32(out, layout::device_group_present_local).is_ok()) m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkAcquireFullScreenExclusiveModeEXT(Marshaler& m) {
    const u64 id = swapchain_arg(m);
    m.set_return(layout::validation_failed);
    std::shared_ptr<SwapchainState> state;
    std::optional<FullScreenHold> predecessor;
    {
        std::lock_guard lock(m_queue_mutex);
        const auto device = m_devices.find(m.arg_ptr(0));
        const auto found = m_swapchains.find(id);
        if (device == m_devices.end() || !device->second.full_screen_enabled || found == m_swapchains.end() ||
            found->second->device != device->first) return acquire_refused(__LINE__);
        // VUID-vkAcquireFullScreenExclusiveModeEXT-swapchain-02674 / -02675 / -02676.
        if (found->second->retired ||
            found->second->full_screen != layout::full_screen_exclusive_application_controlled ||
            (m_full_screen && m_full_screen->swapchain == id)) return acquire_refused(__LINE__);
        state = found->second;
        m.set_return(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED));
        if (m_exclusive_registry->transition) return acquire_refused(__LINE__);
        if (m_full_screen) {
            // The access of a swapchain this one replaced passes on: a
            // retired swapchain cannot release it (-02677). Any other holder
            // has the process' one desktop.
            const auto holder = m_swapchains.find(m_full_screen->swapchain);
            if (m_full_screen->hwnd != state->window.hwnd ||
                (holder != m_swapchains.end() && !holder->second->retired)) return acquire_refused(__LINE__);
            predecessor = m_full_screen;
        } else if (m_exclusive_registry->owner.load() != 0) {
            return acquire_refused(__LINE__);
        }
    }
    const u64 hwnd = state->window.hwnd;
    if (state->window.window_lifetime.expired()) {
        m.set_return(layout::surface_lost);
        return;
    }
    // An application in the background does not take the display.
    if (!m_exclusive_services.application_active()) return acquire_refused(__LINE__);
    const auto display = m_exclusive_display(state->monitor);
    if (!display) return acquire_refused(__LINE__);
    const std::pair extent{state->width, state->height};
    const std::pair native{static_cast<u32>(display->output[2] - display->output[0]),
                           static_cast<u32>(display->output[3] - display->output[1])};

    const Transition transition(*m_exclusive_registry);
    FullScreenHold hold{id, hwnd, extent.first, extent.second, false, false, std::nullopt};
    if (predecessor && std::pair{predecessor->width, predecessor->height} == extent) {
        hold = *predecessor;
        hold.swapchain = id;
    } else if (display->set_mode != extent) {
        const bool change = extent != native;
        if (change && std::ranges::find(display->modes, extent) == display->modes.end()) {
            if (display->modes.empty()) {
                static std::once_flag once;
                std::call_once(once, [] {
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vulkan-1!vkAcquireFullScreenExclusiveModeEXT: a mode "
                                         "switch on a secondary display -> VK_ERROR_INITIALIZATION_FAILED\n");
                });
            }
            return acquire_refused(__LINE__);
        }
        const auto before = m_exclusive_services.window_rect(hwnd);
        // The Space first, as for DXGI: exclusive mode takes over a
        // borderless one before the window leaves the monitor rectangle.
        m_exclusive_services.host_fullscreen(hwnd, true);
        if (!m_exclusive_services.enter_exclusive(hwnd, display->output, extent.first, extent.second, change)) {
            m_exclusive_services.host_fullscreen(hwnd, false);
            return acquire_refused(__LINE__);
        }
        hold.entered = true;
        hold.mode_changed = change;
        // Only a rectangle the transition itself changed is put back.
        if (predecessor) hold.restore = predecessor->restore;
        else if (const auto after = m_exclusive_services.window_rect(hwnd); before && after != before) {
            hold.restore = before;
        }
    }
    {
        std::lock_guard lock(m_queue_mutex);
        // The messages of the transition can run application code.
        const auto found = m_swapchains.find(id);
        if (found != m_swapchains.end() && found->second == state) {
            m_full_screen = hold;
            m_exclusive_registry->owner = owner_token(id);
            state->full_screen_released = false;
            m.set_return(VK_SUCCESS);
            return;
        }
        m_full_screen.reset();
        m_exclusive_registry->owner = 0;
    }
    leave_full_screen(hold);
}

void VulkanManager::impl_vkReleaseFullScreenExclusiveModeEXT(Marshaler& m) {
    const u64 id = swapchain_arg(m);
    m.set_return(layout::validation_failed);
    std::optional<FullScreenHold> hold;
    {
        std::lock_guard lock(m_queue_mutex);
        const auto found = m_swapchains.find(id);
        // VUID-vkReleaseFullScreenExclusiveModeEXT-swapchain-02677 / -02678.
        if (found == m_swapchains.end() || found->second->device != m.arg_ptr(0) || found->second->retired ||
            found->second->full_screen != layout::full_screen_exclusive_application_controlled) return;
        // "The application will not be able to present to the swapchain until
        // exclusive full-screen access is reacquired."
        found->second->full_screen_released = true;
        if (m_full_screen && m_full_screen->swapchain == id) {
            hold = m_full_screen;
            m_full_screen.reset();
            m_exclusive_registry->owner = 0;
        }
    }
    if (hold) leave_full_screen(*hold);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::leave_full_screen(const FullScreenHold& hold) {
    if (!hold.entered) return;
    const Transition transition(*m_exclusive_registry);
    m_exclusive_services.host_fullscreen(hold.hwnd, false);
    m_exclusive_services.leave_exclusive(hold.hwnd, hold.mode_changed, hold.restore);
}

void VulkanManager::end_orphaned_full_screen() {
    FullScreenHold hold;
    {
        std::lock_guard lock(m_queue_mutex);
        if (!m_full_screen || m_swapchains.contains(m_full_screen->swapchain)) return;
        hold = *m_full_screen;
        m_full_screen.reset();
        m_exclusive_registry->owner = 0;
    }
    leave_full_screen(hold);
}

}  // namespace vitreo::winapi::inline vulkan
