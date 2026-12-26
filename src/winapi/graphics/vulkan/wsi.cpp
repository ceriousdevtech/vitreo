// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"
#include "winapi/graphics/vulkan/refusal_log.hpp"
#include "winapi/graphics/vulkan/vulkan_switches.hpp"
#include "winapi/graphics/vulkan/formats.hpp"
#include "winapi/graphics/vulkan/full_screen_info.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "graphics/common/present_rate.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/common/frame_hold.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstdio>

namespace vitreo::winapi::inline vulkan {
namespace {
namespace layout = vulkan_instance_layout;
constexpr u32 min_images = 2;
constexpr u32 max_images = 8;
/// Surface formats, each with VK_COLOR_SPACE_SRGB_NONLINEAR_KHR: the formats a
/// CAMetalLayer presents (BGRA8Unorm, BGRA8Unorm_sRGB, RGB10A2Unorm), named by
/// their VkFormat (format_table.inc maps each to its backend pixel format).
constexpr std::array<u32, 3> surface_formats{layout::format_bgra8, layout::format_bgra8_srgb,
                                             layout::format_a2b10g10r10};
/// Present modes: FIFO (vsync) and IMMEDIATE (vsync off). MAILBOX is not
/// offered: with display sync the drawable pool can block the application,
/// which MAILBOX promises never happens.
constexpr std::array<u32, 2> present_modes{layout::present_fifo, layout::present_immediate};

/// Whether `usage` is one VkFormat `vk`'s optimal tiling supports
/// (VUID-VkSwapchainCreateInfoKHR-imageFormat-01778).
bool swapchain_format_supports(u32 vk, u32 usage) {
    const auto* format = vulkan_formats::find(vk);
    if (!format) return false;
    const u32 features = format->optimal;
    const auto needs = [&](u32 bit, u32 feature) { return !(usage & bit) || (features & feature); };
    return needs(layout::image_transfer_src, layout::ff_transfer_src) &&
           needs(layout::image_transfer_dst, layout::ff_transfer_dst) &&
           needs(layout::image_sampled, layout::ff_sampled) && needs(layout::image_storage, layout::ff_storage) &&
           needs(layout::image_color_attachment | layout::image_input_attachment, layout::ff_color);
}
// supportedUsageFlags: every usage VK_FORMAT_B8G8R8A8_UNORM optimal tiling
// supports (format_table.inc: sampled, storage, color attachment, transfer),
// plus input attachment, which needs only color-attachment support
// (VUID-VkSwapchainCreateInfoKHR-imageFormat-01778).
constexpr u32 usage = layout::image_transfer_src | layout::image_transfer_dst | layout::image_sampled |
                      layout::image_storage | layout::image_color_attachment | layout::image_input_attachment;

bool diagnostics_enabled() {
    static const bool enabled = switches::vulkan::vulkan_diag.enabled();
    return enabled;
}

u64 handle_arg(Marshaler& m, usize& index) {
    const auto low = m.arg(index++);
    if (m.cpu_is_64bit()) return low;
    return low | (u64{m.arg32(index++)} << 32);
}
}

bool VulkanManager::wsi_available() const {
    return m_backend && m_backend->available() && m_client_size && m_presentation_view && m_drawable_lifetime;
}

std::optional<VulkanManager::SurfaceState> VulkanManager::surface_for_device(u64 surface, GuestAddr physical) {
    std::lock_guard lock(m_instance_mutex);
    const auto it = m_surfaces.find(surface);
    if (it == m_surfaces.end()) return {};
    const auto instance = m_instances.find(it->second.instance);
    if (instance == m_instances.end() || instance->second.physical_device != physical) return {};
    return it->second;
}

void VulkanManager::impl_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(Marshaler& m) {
    usize index = 1;
    const auto surface = surface_for_device(handle_arg(m, index), m.arg_ptr(0));
    const auto out = m.arg_ptr(index);
    m.set_return(layout::validation_failed);
    if (!surface || !out || !wsi_available()) return;
    write_surface_capabilities(m, *surface, out);
}

void VulkanManager::write_surface_capabilities(Marshaler& m, const SurfaceState& surface, GuestAddr out) {
    const auto extent = m_client_size(surface.hwnd);
    if (!extent || surface.window_lifetime.expired()) {
        m.set_return(layout::surface_lost);
        return;
    }
    const bool wide = m.cpu_is_64bit();
    const auto write = [&](auto field, u32 value) {
        return m.write_u32(out + field(wide), value).is_ok();
    };
    const auto write_extent = [&](auto field) {
        return m.write_u32(out + field(wide), extent->first).is_ok() &&
               m.write_u32(out + field(wide) + sizeof(u32), extent->second).is_ok();
    };
    if (write(layout::SurfaceCapabilitiesKHR_minImageCount, min_images) &&
        write(layout::SurfaceCapabilitiesKHR_maxImageCount, max_images) &&
        write_extent(layout::SurfaceCapabilitiesKHR_currentExtent) &&
        write_extent(layout::SurfaceCapabilitiesKHR_minImageExtent) &&
        write_extent(layout::SurfaceCapabilitiesKHR_maxImageExtent) &&
        write(layout::SurfaceCapabilitiesKHR_maxImageArrayLayers, 1) &&
        write(layout::SurfaceCapabilitiesKHR_supportedTransforms, layout::transform_identity) &&
        write(layout::SurfaceCapabilitiesKHR_currentTransform, layout::transform_identity) &&
        write(layout::SurfaceCapabilitiesKHR_supportedCompositeAlpha, layout::alpha_opaque) &&
        write(layout::SurfaceCapabilitiesKHR_supportedUsageFlags, usage)) m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkGetPhysicalDeviceSurfaceCapabilities2KHR(Marshaler& m) {
    m.set_return(layout::validation_failed);
    const auto query = surface_info2(m, 1);
    if (!query || !wsi_available()) return;
    const auto surface = surface_for_device(query->surface, m.arg_ptr(0));
    const auto out = m.arg_ptr(2);
    const bool wide = m.cpu_is_64bit();
    if (!surface || !out) return;
    const auto type = m.memory().read_u32(out + layout::SurfaceCapabilities2KHR_sType(wide));
    if (!type || type.value() != layout::SurfaceCapabilities2_type) return;
    // VkSurfaceCapabilitiesFullScreenExclusiveEXT: whether the HMONITOR asked
    // about (pSurfaceCapabilities-pNext-02671 requires one) can be taken.
    if (full_screen_available()) {
        GuestAddr node = m.read_ptr(out + layout::SurfaceCapabilities2KHR_pNext(wide)).value_or(0);
        for (u32 i = 0; node && i < 64; ++i) {
            const auto kind = m.memory().read_u32(node + layout::BaseOutStructure_sType(wide));
            const auto tail = m.read_ptr(node + layout::BaseOutStructure_pNext(wide));
            if (!kind || !tail) return;
            if (kind.value() == layout::SurfaceCapabilitiesFullScreenExclusiveEXT_type) {
                const bool supported = query->monitor && m_exclusive_display(*query->monitor).has_value();
                if (!m.write_u32(node + layout::SurfaceCapabilitiesFullScreenExclusiveEXT_fullScreenExclusiveSupported(wide),
                                 supported ? 1u : 0u)) return;
            }
            node = tail.value();
        }
    }
    write_surface_capabilities(m, *surface, out + layout::SurfaceCapabilities2KHR_surfaceCapabilities(wide));
}

void VulkanManager::impl_vkGetPhysicalDeviceSurfaceFormats2KHR(Marshaler& m) {
    m.set_return(layout::validation_failed);
    const auto query = surface_info2(m, 1);
    if (!query || !wsi_available()) return;
    const auto surface = surface_for_device(query->surface, m.arg_ptr(0));
    const auto count = m.arg_ptr(2);
    const auto out = m.arg_ptr(3);
    if (!surface || !count) return;
    if (surface->window_lifetime.expired()) {
        m.set_return(layout::surface_lost);
        return;
    }
    u32 copied = static_cast<u32>(surface_formats.size());
    if (out) {
        const bool wide = m.cpu_is_64bit();
        const auto capacity = m.memory().read_u32(count);
        if (!capacity) return;
        copied = std::min(copied, capacity.value());
        const u32 stride = wide ? 24 : 16;  // sizeof(VkSurfaceFormat2KHR)
        for (u32 i = 0; i < copied; ++i) {
            const GuestAddr entry = out + u64{i} * stride;
            const auto type = m.memory().read_u32(entry + layout::SurfaceFormat2KHR_sType(wide));
            const auto format = entry + layout::SurfaceFormat2KHR_surfaceFormat(wide);
            // Output chains (VkImageCompressionPropertiesEXT) belong to
            // extensions this instance does not expose: left untouched.
            if (!type || type.value() != layout::SurfaceFormat2_type ||
                !m.write_u32(format, surface_formats[i]) ||
                !m.write_u32(format + sizeof(u32), layout::color_srgb)) return;
        }
    }
    if (m.write_u32(count, copied)) m.set_return(copied < surface_formats.size() ? VK_INCOMPLETE : VK_SUCCESS);
}

void VulkanManager::enumerate_surface_values(Marshaler& m, bool formats) {
    usize index = 1;
    const auto surface = surface_for_device(handle_arg(m, index), m.arg_ptr(0));
    const auto count = m.arg_ptr(index++);
    const auto output = m.arg_ptr(index);
    m.set_return(layout::validation_failed);
    if (!surface || !count || !wsi_available()) return;
    write_surface_values(m, *surface, count, output, formats);
}

void VulkanManager::write_surface_values(Marshaler& m, const SurfaceState& surface, GuestAddr count,
                                         GuestAddr output, bool formats) {
    if (surface.window_lifetime.expired()) {
        m.set_return(layout::surface_lost);
        return;
    }
    const u32 total = static_cast<u32>(formats ? surface_formats.size() : present_modes.size());
    if (!output) {
        if (m.write_u32(count, total).is_ok()) m.set_return(VK_SUCCESS);
        return;
    }
    const auto capacity = m.memory().read_u32(count);
    if (!capacity) return;
    const u32 copied = std::min(total, capacity.value());
    for (u32 i = 0; i < copied; ++i) {
        if (formats) {
            // VkSurfaceFormatKHR {format, colorSpace}.
            if (m.write_u32(output + u64{i} * 8, surface_formats[i]).is_err() ||
                m.write_u32(output + u64{i} * 8 + sizeof(u32), layout::color_srgb).is_err()) return;
        } else if (m.write_u32(output + u64{i} * sizeof(u32), present_modes[i]).is_err()) {
            return;
        }
    }
    if (m.write_u32(count, copied).is_ok()) m.set_return(copied < total ? VK_INCOMPLETE : VK_SUCCESS);
}

void VulkanManager::impl_vkGetPhysicalDeviceSurfaceFormatsKHR(Marshaler& m) {
    enumerate_surface_values(m, true);
}
void VulkanManager::impl_vkGetPhysicalDeviceSurfacePresentModesKHR(Marshaler& m) {
    enumerate_surface_values(m, false);
}

std::optional<u32> VulkanManager::swapchain_chain_modes(Marshaler& m, GuestAddr chain, u32 image_format) {
    const bool wide = m.cpu_is_64bit();
    // pNext: of the structures VkSwapchainCreateInfoKHR may chain, two belong to
    // what this device supports (Vulkan 1.2 + VK_KHR_swapchain). The rest come
    // from extensions it does not expose and are skipped, as the spec requires
    // of every component ("Valid Usage for Structure Pointer Chains").
    u32 group_modes = layout::device_group_present_local;  // default when absent
    std::vector<u32> chained;
    for (auto node = chain, i = GuestAddr{0}; node; ++i) {
        const auto kind = m.memory().read_u32(node + layout::BaseOutStructure_sType(wide));
        const auto tail = m.read_ptr(node + layout::BaseOutStructure_pNext(wide));
        if (!kind || !tail || i >= 64) return std::nullopt;
        // VUID-VkSwapchainCreateInfoKHR-sType-unique.
        if (std::ranges::find(chained, kind.value()) != chained.end()) return std::nullopt;
        chained.push_back(kind.value());
        if (kind.value() == layout::DeviceGroupSwapchainCreateInfoKHR_type) {
            // VUID-VkDeviceGroupSwapchainCreateInfoKHR-modes-parameter.
            const auto modes = m.memory().read_u32(node + layout::DeviceGroupSwapchainCreateInfoKHR_modes(wide));
            if (!modes || (modes.value() & ~layout::device_group_present_all)) return std::nullopt;
            group_modes = modes.value();
        } else if (kind.value() == layout::ImageFormatListCreateInfo_type) {
            // Without MUTABLE_FORMAT at most one view format (flags-04100),
            // compatible with imageFormat (pNext-04099).
            const auto listed = m.memory().read_u32(node + layout::ImageFormatListCreateInfo_viewFormatCount(wide));
            const auto list = m.read_ptr(node + layout::ImageFormatListCreateInfo_pViewFormats(wide));
            if (!listed || !list || listed.value() > 1 || (listed.value() && !list.value())) return std::nullopt;
            if (listed.value()) {
                const auto entry = m.memory().read_u32(list.value());
                const auto* own = vulkan_formats::find(image_format);
                const auto* other = entry ? vulkan_formats::find(entry.value()) : nullptr;
                if (!own || !other || !vulkan_formats::view_compatible(*own, *other)) return std::nullopt;
            }
        }
        node = tail.value();
    }
    return group_modes;
}

std::optional<u32> VulkanManager::present_chain_mode(Marshaler& m, GuestAddr chain, u32 swapchain_count) {
    const bool wide = m.cpu_is_64bit();
    // pNext: VkDeviceGroupPresentInfoKHR is the one chainable structure this
    // device supports (Vulkan 1.1 + VK_KHR_swapchain). The others belong to
    // extensions it does not expose and are skipped ("Valid Usage for
    // Structure Pointer Chains"). Absent, every mask is 1 and mode is LOCAL.
    u32 group_mode = layout::device_group_present_local;
    std::vector<u32> chained;
    for (auto node = chain, i = GuestAddr{0}; node; ++i) {
        const auto kind = m.memory().read_u32(node + layout::BaseOutStructure_sType(wide));
        const auto tail = m.read_ptr(node + layout::BaseOutStructure_pNext(wide));
        if (!kind || !tail || i >= 64) return std::nullopt;
        // VUID-VkPresentInfoKHR-sType-unique.
        if (std::ranges::find(chained, kind.value()) != chained.end()) return std::nullopt;
        chained.push_back(kind.value());
        if (kind.value() == layout::DeviceGroupPresentInfoKHR_type) {
            const auto masks_count = m.memory().read_u32(node + layout::DeviceGroupPresentInfoKHR_swapchainCount(wide));
            const auto masks = m.read_ptr(node + layout::DeviceGroupPresentInfoKHR_pDeviceMasks(wide));
            const auto mode = m.memory().read_u32(node + layout::DeviceGroupPresentInfoKHR_mode(wide));
            // mode-parameter: exactly one VkDeviceGroupPresentModeFlagBitsKHR.
            // swapchainCount-01297: 0 or VkPresentInfoKHR::swapchainCount.
            if (!masks_count || !masks || !mode || std::popcount(mode.value()) != 1 ||
                (mode.value() & ~layout::device_group_present_all) ||
                (masks_count.value() && masks_count.value() != swapchain_count) ||
                (masks_count.value() && !masks.value())) return std::nullopt;
            // mode-01298..01301: in this one-device group presentMask[0] is 1,
            // so LOCAL and REMOTE need exactly bit 0, and SUM and
            // LOCAL_MULTI_DEVICE any subset of it. pDeviceMasks-01302 (the
            // acquire's deviceMask) is 1 too, as vkAcquireNextImage2KHR requires.
            const bool single = mode.value() == layout::device_group_present_local ||
                                mode.value() == (layout::device_group_present_local << 1);
            for (u32 j = 0; j < masks_count.value(); ++j) {
                const auto mask = m.memory().read_u32(masks.value() + u64{j} * sizeof(u32));
                if (!mask || (mask.value() & ~1u) || (single && mask.value() != 1)) return std::nullopt;
            }
            group_mode = mode.value();
        }
        node = tail.value();
    }
    return group_mode;
}

void VulkanManager::impl_vkCreateSwapchainKHR(Marshaler& m) {
    const auto device = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(3);
    m.set_return(layout::validation_failed);
    if (!info || !output || !wsi_available()) return;
    const bool wide = m.cpu_is_64bit();
    const auto field = [&](auto offset) { return m.memory().read_u32(info + offset(wide)); };
    const auto type = field(layout::SwapchainCreateInfoKHR_sType);
    const auto next = m.read_ptr(info + layout::SwapchainCreateInfoKHR_pNext(wide));
    const auto flags = field(layout::SwapchainCreateInfoKHR_flags);
    const auto surface_id = m.memory().read_u64(info + layout::SwapchainCreateInfoKHR_surface(wide));
    const auto count = field(layout::SwapchainCreateInfoKHR_minImageCount);
    const auto pixel = field(layout::SwapchainCreateInfoKHR_imageFormat);
    const auto color = field(layout::SwapchainCreateInfoKHR_imageColorSpace);
    const auto width = field(layout::SwapchainCreateInfoKHR_imageExtent);
    const auto height = m.memory().read_u32(info + layout::SwapchainCreateInfoKHR_imageExtent(wide) + sizeof(u32));
    const auto layers = field(layout::SwapchainCreateInfoKHR_imageArrayLayers);
    const auto requested_usage = field(layout::SwapchainCreateInfoKHR_imageUsage);
    const auto sharing = field(layout::SwapchainCreateInfoKHR_imageSharingMode);
    const auto transform = field(layout::SwapchainCreateInfoKHR_preTransform);
    const auto alpha = field(layout::SwapchainCreateInfoKHR_compositeAlpha);
    const auto mode = field(layout::SwapchainCreateInfoKHR_presentMode);
    const auto clipped = field(layout::SwapchainCreateInfoKHR_clipped);
    const auto old = m.memory().read_u64(info + layout::SwapchainCreateInfoKHR_oldSwapchain(wide));
    if (!type || !next || !flags || !surface_id || !count || !pixel || !color ||
        !width || !height || !layers || !requested_usage || !sharing || !transform ||
        !alpha || !mode || !clipped || !old || type.value() != layout::SwapchainCreateInfoKHR_type) return;

    GuestAddr physical = 0;
    std::shared_ptr<SwapchainState> predecessor;
    bool full_screen_enabled = false;
    {
        std::lock_guard lock(m_queue_mutex.queue);
        const auto parent = m_devices.find(device);
        if (parent == m_devices.end() || !parent->second.swapchain_enabled) return;
        physical = parent->second.physical_device;
        full_screen_enabled = parent->second.full_screen_enabled;
        if (old.value()) {
            const auto previous = m_swapchains.find(old.value());
            if (previous == m_swapchains.end() || previous->second->device != device ||
                previous->second->surface != surface_id.value() || previous->second->retired) return;
            predecessor = previous->second;
            predecessor->retired = true;
            m_fence_changed.notify_all();
        }
    }
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    //
    // flags: every VkSwapchainCreateFlagBitsKHR bit is invalid usage on this
    // device. SPLIT_INSTANCE_BIND_REGIONS needs more than one physical device
    // (VUID-VkSwapchainCreateInfoKHR-physicalDeviceCount-01429), PROTECTED needs
    // VkSurfaceProtectedCapabilitiesKHR::supportsProtected (flags-03187, never
    // reported), MUTABLE_FORMAT needs VK_KHR_swapchain_mutable_format and
    // DEFERRED_MEMORY_ALLOCATION swapchainMaintenance1 (10157), neither exposed.
    if (flags.value()) {
        if (log_refusal()) std::fprintf(stderr, "[vulkan] vkCreateSwapchainKHR: flags 0x%x are invalid usage here\n", flags.value());
        return;
    }
    const auto group_modes = swapchain_chain_modes(m, next.value(), pixel.value());
    if (!group_modes) return;
    std::optional<FullScreenInfo> full_screen = FullScreenInfo{};
    if (full_screen_enabled) {
        full_screen = read_full_screen_info(m, next.value());
        // VUID-VkSurfaceFullScreenExclusiveWin32InfoEXT-hmonitor-02673.
        if (!full_screen || (full_screen->monitor && !m_exclusive_display(*full_screen->monitor))) return;
    }
    if (count.value() < min_images || count.value() > max_images ||
        std::ranges::find(surface_formats, pixel.value()) == surface_formats.end() ||
        color.value() != layout::color_srgb ||
        layers.value() != 1 || !requested_usage.value() || (requested_usage.value() & ~usage) ||
        sharing.value() != layout::sharing_exclusive || transform.value() != layout::transform_identity ||
        alpha.value() != layout::alpha_opaque ||
        std::ranges::find(present_modes, mode.value()) == present_modes.end() ||
        // VUID-VkSwapchainCreateInfoKHR-imageFormat-01778: the usage must be one
        // the format's optimal tiling supports (sRGB formats have no storage).
        !swapchain_format_supports(pixel.value(), requested_usage.value())) {
        if (log_refusal()) {
            std::fprintf(stderr,
                         "[vulkan] vkCreateSwapchainKHR: outside the surface capabilities: images=%u format=%u "
                         "colorspace=%u layers=%u usage=0x%x sharing=%u transform=0x%x alpha=0x%x mode=%u\n",
                         count.value(), pixel.value(), color.value(), layers.value(), requested_usage.value(),
                         sharing.value(), transform.value(), alpha.value(), mode.value());
        }
        return;
    }

    const auto backend_format = vulkan_formats::find(pixel.value())->pixel;
    const auto surface = surface_for_device(surface_id.value(), physical);
    if (!surface) return;
    const auto extent = m_client_size(surface->hwnd);
    if (!extent || surface->window_lifetime.expired()) {
        m.set_return(layout::surface_lost);
        return;
    }
    if (!width.value() || !height.value() || *extent != std::pair{width.value(), height.value()}) {
        m.set_return(layout::out_of_date);
        return;
    }
    {
        std::lock_guard lock(m_queue_mutex.queue);
        for (const auto& [id, swapchain] : m_swapchains) {
            if (swapchain != predecessor && !swapchain->retired &&
                swapchain->window.hwnd == surface->hwnd && !swapchain->window.window_lifetime.expired()) {
                m.set_return(layout::native_window_in_use);
                return;
            }
        }
    }
    auto view = m_presentation_view(surface->hwnd);
    if (!view || surface->window_lifetime.expired()) {
        m.set_return(layout::surface_lost);
        return;
    }
    ::vitreo::graphics::BackendSwapChainDesc desc{};
    desc.native_view = view.get();
    desc.width = width.value();
    desc.height = height.value();
    desc.pixel_format = backend_format;
    desc.vsync = mode.value() != layout::present_immediate;
    desc.preserve_sibling_metal_layers = predecessor != nullptr;
    auto chain = m_backend->create_swap_chain(desc);
    if (!chain || !chain->valid()) {
        m.set_return(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED));
        return;
    }
    if (surface->window_lifetime.expired()) {
        m.set_return(layout::surface_lost);
        return;
    }
    auto state = std::make_shared<SwapchainState>();
    state->device = device;
    state->surface = surface_id.value();
    state->window = *surface;
    state->width = width.value();
    state->height = height.value();
    state->group_modes = *group_modes;
    state->full_screen = full_screen->mode;
    state->monitor = full_screen->monitor.value_or(0);
    state->immediate = mode.value() == layout::present_immediate;
    state->view = std::move(view);
    state->backend = std::move(chain);
    const auto id = allocate_handle();
    std::vector<ImageState> images;
    for (u32 i = 0; i < count.value(); ++i) {
        ::vitreo::graphics::BackendTexture2DDesc texture{};
        texture.width = state->width;
        texture.height = state->height;
        texture.pixel_format = backend_format;
        texture.render_target = true;
        texture.shader_resource = true;  // as every vkCreateImage texture
        texture.unordered_access = (requested_usage.value() & layout::image_storage) != 0;
        ImageState image{};
        image.device = device;
        image.width = state->width;
        image.height = state->height;
        image.vk_format = pixel.value();
        image.format = vulkan_formats::find(pixel.value());
        image.mip_levels = 1;
        image.array_layers = 1;
        image.pixel_format = backend_format;
        image.usage = requested_usage.value();
        image.layouts.front() = layout::layout_undefined;
        image.swapchain = id;
        image.texture = m_backend->create_texture_2d(texture, nullptr, 0);
        image.bound = image.texture && image.texture->valid();
        if (!image.bound) {
            m.set_return(layout::out_of_device_memory);
            return;
        }
        images.push_back(std::move(image));
        state->images.push_back(allocate_handle());
        state->acquired.push_back(false);
        state->released.push_back(0);
    }
    std::lock_guard lock(m_queue_mutex);
    if (m.write_u64(output, id).is_err()) return;
    for (usize i = 0; i < images.size(); ++i) m_images.emplace(state->images[i], std::move(images[i]));
    m_swapchains.emplace(id, std::move(state));
    if (diagnostics_enabled()) {
        std::fprintf(stderr, "[vulkan] FIFO swapchain created %ux%u images=%u\n",
                     width.value(), height.value(), count.value());
    }
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroySwapchainKHR(Marshaler& m) {
    usize index = 1;
    const auto chain = handle_arg(m, index);
    if (!chain) return;
    std::shared_ptr<SwapchainState> released;
    {
        std::unique_lock lock(m_queue_mutex);
        // A queued present still reads the images.
        wait_queue_submitted(lock);
        const auto it = m_swapchains.find(chain);
        if (it == m_swapchains.end() || it->second->device != m.arg_ptr(0)) return;
        released = std::move(it->second);
        erase_images(released->images);
        ++m_object_epoch;
        m_swapchains.erase(it);
        m_fence_changed.notify_all();
    }
    end_orphaned_full_screen();
}

void VulkanManager::impl_vkGetSwapchainImagesKHR(Marshaler& m) {
    usize index = 1;
    const auto chain = handle_arg(m, index);
    const auto count = m.arg_ptr(index++);
    const auto output = m.arg_ptr(index);
    std::lock_guard lock(m_queue_mutex);
    const auto it = m_swapchains.find(chain);
    m.set_return(layout::validation_failed);
    if (!count || it == m_swapchains.end() || it->second->device != m.arg_ptr(0)) return;
    const auto& images = it->second->images;
    u32 copied = static_cast<u32>(images.size());
    if (output) {
        const auto capacity = m.memory().read_u32(count);
        if (!capacity) return;
        copied = std::min(copied, capacity.value());
        for (u32 i = 0; i < copied; ++i) {
            if (m.write_u64(output + u64{i} * sizeof(u64), images[i]).is_err()) return;
        }
    }
    if (m.write_u32(count, copied).is_ok()) {
        m.set_return(copied < images.size() ? VK_INCOMPLETE : VK_SUCCESS);
    }
}

void VulkanManager::impl_vkAcquireNextImageKHR(Marshaler& m) {
    usize index = 1;
    const auto chain = handle_arg(m, index);
    const auto timeout = handle_arg(m, index);
    const auto semaphore = handle_arg(m, index);
    const auto fence = handle_arg(m, index);
    acquire_next_image(m, chain, timeout, semaphore, fence, m.arg_ptr(index));
}

// VK_KHR_swapchain's Vulkan 1.1 device-group commands. Vitreo's device group
// is one physical device with a presentation engine, so (VkDeviceGroupPresent
// CapabilitiesKHR) presentMask[0] has bit 0 set, every other entry is 0, and
// modes is exactly VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR.
void VulkanManager::impl_vkGetDeviceGroupPresentCapabilitiesKHR(Marshaler& m) {
    const auto device = m.arg_ptr(0);
    const auto out = m.arg_ptr(1);
    m.set_return(layout::validation_failed);
    if (!out || !has_device(device)) return;
    const bool wide = m.cpu_is_64bit();
    const auto type = m.memory().read_u32(out + layout::DeviceGroupPresentCapabilitiesKHR_sType(wide));
    const auto next = m.read_ptr(out + layout::DeviceGroupPresentCapabilitiesKHR_pNext(wide));
    if (!type || !next || type.value() != layout::DeviceGroupPresentCapabilitiesKHR_type || next.value()) return;
    const GuestAddr mask = out + layout::DeviceGroupPresentCapabilitiesKHR_presentMask(wide);
    for (u32 i = 0; i < layout::max_device_group_size; ++i)
        if (m.write_u32(mask + i * sizeof(u32), i == 0 ? 1u : 0u).is_err()) return;
    if (m.write_u32(out + layout::DeviceGroupPresentCapabilitiesKHR_modes(wide),
                    layout::device_group_present_local).is_ok())
        m.set_return(VK_SUCCESS);
}

// The modes must be a subset of vkGetDeviceGroupPresentCapabilitiesKHR's.
void VulkanManager::impl_vkGetDeviceGroupSurfacePresentModesKHR(Marshaler& m) {
    usize index = 1;
    const u64 surface_handle = handle_arg(m, index);
    const auto out = m.arg_ptr(index);
    const auto device = m.arg_ptr(0);
    m.set_return(layout::validation_failed);
    if (!out || !wsi_available()) return;
    u64 physical = 0;
    {
        std::lock_guard lock(m_queue_mutex);
        const auto it = m_devices.find(device);
        if (it == m_devices.end()) return;
        physical = it->second.physical_device;
    }
    const auto surface = surface_for_device(surface_handle, static_cast<GuestAddr>(physical));
    if (!surface) return;
    if (surface->window_lifetime.expired() || !m_client_size(surface->hwnd)) {
        m.set_return(layout::surface_lost);
        return;
    }
    if (m.write_u32(out, layout::device_group_present_local).is_ok()) m.set_return(VK_SUCCESS);
}

// The regions of the surface this physical device presents to: the whole
// client area (one rectangle; the rectangles must not overlap).
void VulkanManager::impl_vkGetPhysicalDevicePresentRectanglesKHR(Marshaler& m) {
    usize index = 1;
    const auto surface = surface_for_device(handle_arg(m, index), m.arg_ptr(0));
    const auto count = m.arg_ptr(index++);
    const auto rects = m.arg_ptr(index);
    m.set_return(layout::validation_failed);
    if (!surface || !count || !wsi_available()) return;
    const auto extent = m_client_size(surface->hwnd);
    if (surface->window_lifetime.expired() || !extent) {
        m.set_return(layout::surface_lost);
        return;
    }
    if (!rects) {
        if (m.write_u32(count, 1).is_ok()) m.set_return(VK_SUCCESS);
        return;
    }
    const auto capacity = m.memory().read_u32(count);
    if (!capacity) return;
    if (capacity.value() == 0) {
        if (m.write_u32(count, 0).is_ok()) m.set_return(VK_INCOMPLETE);
        return;
    }
    const bool wide = m.cpu_is_64bit();
    const GuestAddr offset = rects + layout::Rect2D_offset(wide);
    const GuestAddr size = rects + layout::Rect2D_extent(wide);
    if (m.write_u32(offset, 0).is_err() || m.write_u32(offset + sizeof(i32), 0).is_err() ||
        m.write_u32(size, extent->first).is_err() || m.write_u32(size + sizeof(u32), extent->second).is_err())
        return;
    if (m.write_u32(count, 1).is_ok()) m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkAcquireNextImage2KHR(Marshaler& m) {
    const auto info = m.arg_ptr(1);
    m.set_return(layout::validation_failed);
    if (!info) return;
    const bool wide = m.cpu_is_64bit();
    const auto type = m.memory().read_u32(info + layout::AcquireNextImageInfoKHR_sType(wide));
    const auto next = m.read_ptr(info + layout::AcquireNextImageInfoKHR_pNext(wide));
    const auto mask = m.memory().read_u32(info + layout::AcquireNextImageInfoKHR_deviceMask(wide));
    const auto chain = m.memory().read_u64(info + layout::AcquireNextImageInfoKHR_swapchain(wide));
    const auto timeout = m.memory().read_u64(info + layout::AcquireNextImageInfoKHR_timeout(wide));
    const auto semaphore = m.memory().read_u64(info + layout::AcquireNextImageInfoKHR_semaphore(wide));
    const auto fence = m.memory().read_u64(info + layout::AcquireNextImageInfoKHR_fence(wide));
    if (!type || !next || !mask || !chain || !timeout || !semaphore || !fence ||
        type.value() != layout::AcquireNextImageInfoKHR_type || next.value() || mask.value() != 1) return;
    acquire_next_image(m, chain.value(), timeout.value(), semaphore.value(), fence.value(), m.arg_ptr(2));
}

void VulkanManager::acquire_next_image(Marshaler& m, u64 chain, u64 timeout, u64 semaphore, u64 fence,
                                       GuestAddr output) {
    using namespace std::chrono;
    const auto start = steady_clock::now();
    const auto device = m.arg_ptr(0);
    m.set_return(layout::validation_failed);
    if (!output || (!semaphore && !fence)) return;
    QueueLock lock(m_queue_mutex.queue);
    for (;;) {
        const auto owner = m_devices.find(device);
        if (owner == m_devices.end()) return;
        if (owner->second.lost) { m.set_return(layout::device_lost); return; }
        const auto it = m_swapchains.find(chain);
        if (it == m_swapchains.end() || it->second->device != device) return;
        auto& state = *it->second;
        if (state.window.window_lifetime.expired()) {
            m.set_return(layout::surface_lost);
            return;
        }
        const auto extent = m_client_size(state.window.hwnd);
        if (state.retired || state.present_failed || !extent || *extent != std::pair{state.width, state.height}) {
            m.set_return(layout::out_of_date);
            return;
        }
        // Any image the presentation engine is done with may be returned
        // (spec, vkAcquireNextImageKHR). The one idle longest is: an
        // application keeps its frames' fences and memory by image index, and
        // always getting the image it presented last made it wait for the
        // frame just submitted, so the CPU and the GPU took turns.
        std::optional<u32> ready;
        for (u32 i = 0; i < state.acquired.size(); ++i) {
            if (!state.acquired[i] && (!ready || state.released[i] < state.released[*ready])) ready = i;
        }
        if (ready) {
            const auto s = m_semaphores.find(semaphore);
            const auto f = m_fences.find(fence);
            // VUID-vkAcquireNextImageKHR-semaphore-01286/-03265: an unsignalled
            // binary semaphore with no signal queued.
            if (semaphore && (s == m_semaphores.end() || s->second.device != device || s->second.timeline ||
                              s->second.signaled || s->second.pending)) return;
            if (fence && (f == m_fences.end() || f->second.device != device || f->second.signaled || f->second.pending)) return;
            const u32 slot = *ready;
            if (m.write_u32(output, slot).is_err()) return;
            state.acquired[slot] = true;
            if (semaphore) s->second.signaled = s->second.pending = true;
            if (fence) f->second.signaled = true;
            m_fence_changed.notify_all();
            m.set_return(VK_SUCCESS);
            return;
        }
        if (!timeout) { m.set_return(layout::not_ready); return; }
        const auto elapsed = static_cast<u64>(duration_cast<nanoseconds>(steady_clock::now() - start).count());
        if (elapsed >= timeout) { m.set_return(layout::timeout); return; }
        const diagnostics::wait_trace::Reason why(diagnostics::wait_trace::Kind::VkAcquire, chain,
                                                  reinterpret_cast<u64>(&state));
        m_fence_changed.wait_for(lock, nanoseconds(std::min<u64>(timeout - elapsed, 10000000)));
    }
}

namespace {

/// Diagnostic: touch /tmp/vitreo-vulkan-frame and the next present writes the
/// presented image, at half size, to /tmp/vitreo-vulkan-frame.<pid>.ppm (the
/// marker is removed). An unattended run can check the picture without the
/// desktop, which a locked screen does not show.
void dump_frame_if_asked(::vitreo::graphics::GraphicsBackendDevice& backend,
                         ::vitreo::graphics::BackendTexture2D& texture, u32 width, u32 height) {
    static std::atomic<u32> tick{0};
    if ((tick.fetch_add(1, std::memory_order_relaxed) & 7) != 0) return;
    constexpr const char* marker = "/tmp/vitreo-vulkan-frame";
    if (::access(marker, F_OK) != 0 || ::unlink(marker) != 0) return;
    using Format = ::vitreo::graphics::PixelFormat;
    const auto format = texture.desc().pixel_format;
    const bool bgra = format == Format::BGRA8Unorm || format == Format::BGRA8Unorm_sRGB;
    if (!bgra && format != Format::RGBA8Unorm && format != Format::RGBA8Unorm_sRGB) return;
    (void)backend.wait_idle();
    std::vector<u8> raw(static_cast<usize>(width) * height * 4);
    if (raw.empty() || !texture.readback(0, raw.data(), usize{width} * 4)) return;
    char path[96];
    std::snprintf(path, sizeof(path), "%s.%d.ppm", marker, static_cast<int>(::getpid()));
    std::FILE* file = std::fopen(path, "wb");
    if (file == nullptr) return;
    std::fprintf(file, "P6\n%u %u\n255\n", width / 2, height / 2);
    std::vector<u8> row(static_cast<usize>(width / 2) * 3);
    for (u32 y = 0; y < height / 2; ++y) {
        for (u32 x = 0; x < width / 2; ++x) {
            const u8* from = raw.data() + (usize{y} * 2 * width + usize{x} * 2) * 4;
            u8* to = row.data() + usize{x} * 3;
            to[0] = from[bgra ? 2 : 0];
            to[1] = from[1];
            to[2] = from[bgra ? 0 : 2];
        }
        std::fwrite(row.data(), 1, row.size(), file);
    }
    std::fclose(file);
}

} // namespace

void VulkanManager::run_present(QueueLock& lock, QueueWork&& work, bool success) {
    std::shared_ptr<::vitreo::graphics::GpuCompletion> completion;
    std::vector<bool> shown(work.presented.size(), true);
    if (success) {
        lock.unlock();
        for (usize i = 0; i < work.presented.size(); ++i) {
            const auto& [chain, index, texture] = work.presented[i];
            if (!texture) continue;
            dump_frame_if_asked(*m_backend, *texture, chain->width, chain->height);
            ::vitreo::graphics::note_present_api(::vitreo::graphics::PresentApi::Vulkan);
            shown[i] = chain->backend->present_texture(texture, chain->immediate ? 0 : 1, 0);
        }
        // Handed to the backend; the retirer waits for the GPU to run it.
        completion = m_backend->flush_completion();
        success = completion != nullptr || m_backend->wait_idle();
        lock.lock();
    }
    for (usize i = 0; i < shown.size(); ++i) {
        if (!shown[i]) work.presented[i].chain->present_failed = true;
    }
    push_in_flight(std::move(work), std::move(completion), success);
}

void VulkanManager::impl_vkQueuePresentKHR(Marshaler& m) {
    diagnostics::wait_trace::frame();
    const auto queue = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const bool wide = m.cpu_is_64bit();
    m.set_return(layout::validation_failed);
    if (!info) return;
    const auto type = m.memory().read_u32(info + layout::PresentInfoKHR_sType(wide));
    const auto next = m.read_ptr(info + layout::PresentInfoKHR_pNext(wide));
    const auto wait_count = m.memory().read_u32(info + layout::PresentInfoKHR_waitSemaphoreCount(wide));
    const auto waits = m.read_ptr(info + layout::PresentInfoKHR_pWaitSemaphores(wide));
    const auto count = m.memory().read_u32(info + layout::PresentInfoKHR_swapchainCount(wide));
    const auto chains = m.read_ptr(info + layout::PresentInfoKHR_pSwapchains(wide));
    const auto indices = m.read_ptr(info + layout::PresentInfoKHR_pImageIndices(wide));
    const auto results = m.read_ptr(info + layout::PresentInfoKHR_pResults(wide));
    if (!type || !next || !wait_count || !waits || !count || !chains || !indices || !results ||
        type.value() != layout::PresentInfoKHR_type || !count.value() || !chains.value() ||
        !indices.value() || (wait_count.value() && !waits.value())) return;
    const auto group_mode = present_chain_mode(m, next.value(), count.value());
    if (!group_mode) return;
    if (const auto first = m.memory().read_u64(chains.value())) hold_frame_to_limit(first.value());
    QueueLock lock(m_queue_mutex.queue);
    const auto parent = std::ranges::find_if(m_devices, [queue](const auto& entry) { return entry.second.queue_handle == queue; });
    if (parent == m_devices.end() || !parent->second.swapchain_enabled) return;
    const auto device = parent->first;
    if (parent->second.lost) { m.set_return(layout::device_lost); return; }
    // VUID-VkPresentInfoKHR-pWaitSemaphores-03268: each wait semaphore has a
    // signal queued (or made) before, as the queued work leaves it.
    std::vector<u64> consume;
    for (u32 i = 0; i < wait_count.value(); ++i) {
        const auto value = m.memory().read_u64(waits.value() + u64{i} * sizeof(u64));
        if (!value) return;
        const auto semaphore = m_semaphores.find(value.value());
        if (semaphore == m_semaphores.end() || semaphore->second.device != device || semaphore->second.timeline ||
            !semaphore->second.pending || std::ranges::find(consume, value.value()) != consume.end()) return;
        consume.push_back(value.value());
    }
    std::vector<QueueWork::Present> presents;
    for (u32 i = 0; i < count.value(); ++i) {
        const auto id = m.memory().read_u64(chains.value() + u64{i} * sizeof(u64));
        const auto slot = m.memory().read_u32(indices.value() + u64{i} * sizeof(u32));
        if (!id || !slot) return;
        const auto it = m_swapchains.find(id.value());
        // VUID-VkDeviceGroupPresentInfoKHR-mode-01303: a mode the swapchain was created with.
        if (it == m_swapchains.end() || it->second->device != device || slot.value() >= it->second->images.size() ||
            !it->second->acquired[slot.value()] || !(it->second->group_modes & *group_mode)) return;
        const auto& image = m_images.at(it->second->images[slot.value()]);
        // VUID-VkPresentInfoKHR-pImageIndices-01430: in PRESENT_SRC_KHR once
        // the work queued before has run (layouts follow submitted work).
        if (image.layouts.front() != layout::layout_present) return;
        if (std::ranges::any_of(presents, [&](const auto& p) { return p.chain == it->second; })) return;
        presents.push_back({it->second, slot.value(), image.texture.get()});
    }
    std::vector<u32> statuses;
    u32 overall = VK_SUCCESS;
    for (auto& present : presents) {
        auto& state = *present.chain;
        const auto extent = m_client_size(state.window.hwnd);
        u32 result = VK_SUCCESS;
        if (state.window.window_lifetime.expired()) result = layout::surface_lost;
        else if (state.full_screen_released) result = layout::full_screen_exclusive_mode_lost;
        else if (state.present_failed || !extent || *extent != std::pair{state.width, state.height}) {
            result = layout::out_of_date;
        }
        if (result != VK_SUCCESS) present.texture = nullptr;
        if (result != VK_SUCCESS && overall == VK_SUCCESS) overall = result;
        statuses.push_back(result);
    }
    // The present is a queue operation (spec "Queue Operation Ordering"): it
    // follows the work queued before it, its semaphore waits retire with it,
    // and its images return to acquisition once it has run. The caller goes
    // on recording: the presentation engine waits, not the caller.
    QueueWork work;
    work.device = device;
    for (const auto id : consume) {
        m_semaphores.at(id).pending = false;
        work.binary.push_back({id, false});
    }
    work.presented = std::move(presents);
    enqueue_work(std::move(work));
    lock.unlock();
    for (usize i = 0; i < statuses.size(); ++i) {
        if (results.value()) (void)m.write_u32(results.value() + i * sizeof(u32), statuses[i]);
    }
    if (diagnostics_enabled()) {
        std::fprintf(stderr, "[vulkan] FIFO present count=%zu result=0x%x\n",
                     statuses.size(), overall);
    }
    m.set_return(overall);
}


void VulkanManager::impl_vkDestroySemaphore(Marshaler& m) {
    usize index = 1;
    const auto id = handle_arg(m, index);
    if (!id) return;
    std::lock_guard lock(m_queue_mutex.queue);
    const auto it = m_semaphores.find(id);
    if (it != m_semaphores.end() && it->second.device == m.arg_ptr(0)) m_semaphores.erase(it);
}
} // namespace vitreo::winapi::vulkan
