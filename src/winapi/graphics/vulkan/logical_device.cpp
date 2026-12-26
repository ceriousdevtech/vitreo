// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "graphics/contracts/backend_device.hpp"
#include "winapi/graphics/vulkan/chain.hpp"
#include "winapi/graphics/vulkan/feature_table.hpp"
#include "winapi/graphics/vulkan/promoted_extensions.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/layer_layout.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_set>

/// @file logical_device.cpp
/// @brief Vulkan logical devices, their queues, and fences.
///
/// vkCreateDevice, vkDestroyDevice, vkGetDeviceQueue / vkGetDeviceQueue2,
/// and vkCreateFence, vkDestroyFence, vkGetFenceStatus, vkResetFences and
/// vkWaitForFences.

namespace vitreo::winapi::inline vulkan {

// =============================================================================
// Logical device
// =============================================================================

/// vkCreateDevice's own work: the export when the instance has no layer
/// chain, the terminator under one (`pending`: the device object and dispatch
/// key the trampoline made, and the device extensions the enabled layers
/// provide).
void VulkanManager::create_device_core(Marshaler& m, const PendingObject* pending) {
    // VkResult vkCreateDevice(VkPhysicalDevice, const VkDeviceCreateInfo*,
    //                         const VkAllocationCallbacks*, VkDevice*)
    const GuestAddr physical_device = m.arg_ptr(0);
    const GuestAddr create_info = m.arg_ptr(1);
    const GuestAddr out_device = m.arg_ptr(3);
    if (out_device == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    (void)m.write_ptr(out_device, 0);

    if (!owns_physical_device(physical_device)) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }

    bool swapchain_enabled = false, full_screen_enabled = false, requirements2_enabled = false, bind_memory2_enabled = false;
    std::array<bool, static_cast<usize>(vulkan_features::FeatureFlag::Count)> enabled{};
    std::vector<std::string> enabled_extensions;
    if (create_info) {
        namespace layout = vulkan_instance_layout;
        const bool wide = m.cpu_is_64bit();
        const auto base_features = m.read_ptr(create_info + layout::DeviceCreateInfo_pEnabledFeatures(wide));
        const auto next = m.read_ptr(create_info + layout::DeviceCreateInfo_pNext(wide));
        m.set_return(layout::validation_failed);
        if (!base_features || !next) return;
        GuestAddr features = base_features.value();
        auto chain = next.value();
        // Refusals are collected so one call reports every unsupported request.
        u32 refusal = 0;
        // Members of `entry` at `base` the caller set and this device lacks;
        // the enabled ones switch on the DeviceState flags they map to.
        const auto check = [&](GuestAddr base, const vulkan_features::FeatureStruct& entry,
                               const char* name) -> bool {
            std::string refused;
            for (u32 offset = entry.first(wide); offset < vulkan_features::end(entry, wide); offset += sizeof(u32)) {
                const auto requested = m.memory().read_u32(base + offset);
                if (!requested) return false;
                if (requested.value() && !vulkan_features::supported(entry, offset, wide)) {
                    refused += " " + std::to_string((offset - entry.first(wide)) / sizeof(u32));
                } else if (requested.value()) {
                    for (const auto& mapping : vulkan_features::mappings) {
                        if (mapping.type == entry.type && mapping.member(wide) == offset) {
                            enabled[static_cast<usize>(mapping.flag)] = true;
                        }
                    }
                }
            }
            if (!refused.empty()) {
                // Member indices in vulkan_core.h declaration order.
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vulkan-1!vkCreateDevice: %s members%s\n",
                             name, refused.c_str());
                refusal = layout::feature_not_present;
            }
            return true;
        };
        std::vector<u32> seen;
        // Each structure type may appear once (VUID-VkDeviceCreateInfo-sType-unique),
        // except VkDevicePrivateDataCreateInfo and VkDeviceDeviceMemoryReportCreateInfoEXT,
        // whose extensions are not exposed (skipped like every unknown structure).
        const bool chain_ok = vulkan_chain::walk(m, chain, [&](u32 type, GuestAddr node) {
            seen.push_back(type);
            if (type == layout::Features2_type) {
                if (features) return false;  // VUID-VkDeviceCreateInfo-pNext-00373
                features = node + layout::PhysicalDeviceFeatures2_features(wide);
            } else if (const auto* entry = vulkan_features::find(type)) {
                return check(node, *entry, "feature structure");
            } else if (type == layout::DeviceGroupDeviceCreateInfo_type) {
                // Core 1.1: the group's devices. This group has one member, so
                // the list is empty (as if absent) or names this physical device
                // (VUID-VkDeviceGroupDeviceCreateInfo-pPhysicalDevices-00375/-00376).
                const auto count = m.memory().read_u32(node + layout::DeviceGroupDeviceCreateInfo_physicalDeviceCount(wide));
                const auto list = m.read_ptr(node + layout::DeviceGroupDeviceCreateInfo_pPhysicalDevices(wide));
                if (!count || !list || count.value() > 1 || (count.value() && !list.value())) return false;
                if (count.value()) {
                    const auto member = m.read_ptr(list.value());
                    if (!member || member.value() != physical_device) return false;
                }
            } else {
                // A structure of an extension this device does not expose.
                VITREO_TRACE("[vulkan] vkCreateDevice: skipped chained sType %u\n", type);
            }
            return true;
        }, {layout::DevicePrivateDataCreateInfo_type, layout::DeviceDeviceMemoryReportCreateInfoEXT_type,
            // Under a layer chain the loader's VkLayerDeviceCreateInfo nodes.
            vulkan_layer_layout::loader_device_create_info_type});
        if (!chain_ok) return;
        // pQueueCreateInfos: one queue family (index 0) with one queue.
        const auto flags = m.memory().read_u32(create_info + layout::DeviceCreateInfo_flags(wide));
        const auto queue_count = m.memory().read_u32(create_info + layout::DeviceCreateInfo_queueCreateInfoCount(wide));
        const auto queues = m.read_ptr(create_info + layout::DeviceCreateInfo_pQueueCreateInfos(wide));
        // VUID-VkDeviceCreateInfo-flags-zerobitmask.
        if (!flags || !queue_count || !queues || flags.value() || (queue_count.value() && !queues.value())) return;
        const u32 stride = wide ? 40 : 24;  // sizeof(VkDeviceQueueCreateInfo)
        std::vector<u32> families;
        for (u32 q = 0; q < queue_count.value(); ++q) {
            const GuestAddr entry = queues.value() + u64{q} * stride;
            const auto q_type = m.memory().read_u32(entry + layout::DeviceQueueCreateInfo_sType(wide));
            const auto q_next = m.read_ptr(entry + layout::DeviceQueueCreateInfo_pNext(wide));
            const auto q_flags = m.memory().read_u32(entry + layout::DeviceQueueCreateInfo_flags(wide));
            const auto family = m.memory().read_u32(entry + layout::DeviceQueueCreateInfo_queueFamilyIndex(wide));
            const auto count = m.memory().read_u32(entry + layout::DeviceQueueCreateInfo_queueCount(wide));
            const auto priorities = m.read_ptr(entry + layout::DeviceQueueCreateInfo_pQueuePriorities(wide));
            if (!q_type || !q_next || !q_flags || !family || !count || !priorities ||
                q_type.value() != layout::DeviceQueueCreateInfo_type) return;
            // VkDeviceQueueGlobalPriorityCreateInfoKHR's extension is not exposed: skipped.
            if (!vulkan_chain::walk(m, q_next.value(), [](u32, GuestAddr) { return true; })) return;
            // PROTECTED needs protectedMemory (not offered); the family index is
            // below queueFamilyPropertyCount and its queueCount bounds the count
            // (VUID-VkDeviceQueueCreateInfo-flags-02861/-queueFamilyIndex-00381/-queueCount-00382).
            if (q_flags.value() || family.value() != 0 || count.value() < 1 || count.value() > 1 ||
                !priorities.value()) return;
            // VUID-VkDeviceCreateInfo-queueFamilyIndex-02802: families are unique.
            if (std::ranges::find(families, family.value()) != families.end()) return;
            families.push_back(family.value());
            // VUID-VkDeviceQueueCreateInfo-pQueuePriorities-00383: each in [0, 1].
            for (u32 p = 0; p < count.value(); ++p) {
                const auto bits = m.memory().read_u32(priorities.value() + u64{p} * sizeof(float));
                if (!bits) return;
                const float priority = std::bit_cast<float>(bits.value());
                if (!(priority >= 0.0f && priority <= 1.0f)) return;
            }
        }
        // VUID-VkDeviceCreateInfo-pNext-02830: the 1.2 aggregate excludes the
        // structures it promotes.
        const auto has = [&](u32 type) { return std::find(seen.begin(), seen.end(), type) != seen.end(); };
        // VUID-VkDeviceCreateInfo-pNext-02830/-02829: an aggregate excludes the
        // structures it promotes.
        constexpr u32 promoted12[]{
            layout::ScalarBlockLayoutFeatures_type, layout::UniformBufferStandardLayoutFeatures_type,
            layout::Storage8BitFeatures_type, layout::ShaderAtomicInt64Features_type,
            layout::ShaderFloat16Int8Features_type, layout::DescriptorIndexingFeatures_type,
            layout::ImagelessFramebufferFeatures_type, layout::SubgroupExtendedTypesFeatures_type,
            layout::SeparateDepthStencilLayoutsFeatures_type, layout::HostQueryResetFeatures_type,
            layout::TimelineSemaphoreFeatures_type, layout::BufferDeviceAddressFeatures_type,
            layout::VulkanMemoryModelFeatures_type};
        constexpr u32 promoted11[]{
            layout::Storage16BitFeatures_type, layout::MultiviewFeatures_type, layout::VariablePointersFeatures_type,
            layout::ProtectedMemoryFeatures_type, layout::SamplerYcbcrFeatures_type,
            layout::ShaderDrawParametersFeatures_type};
        if (has(layout::Vulkan12Features_type) && std::ranges::any_of(promoted12, has)) return;
        if (has(layout::Vulkan11Features_type) && std::ranges::any_of(promoted11, has)) return;
        if (features && !check(features, vulkan_features::core, "VkPhysicalDeviceFeatures")) return;
        const auto count = m.memory().read_u32(create_info + layout::DeviceCreateInfo_enabledExtensionCount(wide));
        const auto names = m.read_ptr(create_info + layout::DeviceCreateInfo_ppEnabledExtensionNames(wide));
        if (!count || !names || (count.value() && !names.value())) {
            m.set_return(layout::validation_failed);
            return;
        }
        for (u32 i = 0; i < count.value(); ++i) {
            const auto address = m.read_ptr(names.value() + u64{i} * (wide ? 8 : 4));
            if (!address || !address.value()) {
                m.set_return(layout::validation_failed);
                return;
            }
            const auto name = m.read_ansi_string(address.value(), 256);
            // An enabled layer's device extension is the layer's to implement.
            if (name && pending && std::ranges::find(pending->layer_extensions, name.value()) !=
                                       pending->layer_extensions.end()) continue;
            if (name && name.value() == "VK_KHR_get_memory_requirements2") requirements2_enabled = true;
            else if (name && name.value() == "VK_KHR_bind_memory2") bind_memory2_enabled = true;
            else if (name && vulkan_extensions::promoted_device_extension(name.value())) {
                enabled_extensions.push_back(name.value());
            }
            else if (name && (name.value() == "VK_KHR_dedicated_allocation" ||
                              name.value() == "VK_KHR_maintenance2" ||
                              name.value() == "VK_EXT_scalar_block_layout")) continue;
            else if (name && name.value() == "VK_KHR_swapchain" && wsi_available()) swapchain_enabled = true;
            else if (name && name.value() == "VK_EXT_full_screen_exclusive" && full_screen_available()) {
                full_screen_enabled = true;
            }
            else {
                if (name) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vulkan-1!vkCreateDevice: device extension %s\n",
                                       name.value().c_str());
                if (!refusal) refusal = static_cast<u32>(VK_ERROR_EXTENSION_NOT_PRESENT);
            }
        }
        if (refusal) {
            m.set_return(refusal);
            return;
        }
    }

    if (!m_backend || !m_backend->available()) {
        VITREO_TRACE("[vulkan] vkCreateDevice: graphics backend unavailable\n");
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }

    std::lock_guard lock(m_queue_mutex);
    DeviceState device;
    device.physical_device = physical_device;
    device.swapchain_enabled = swapchain_enabled;
    device.full_screen_enabled = full_screen_enabled;
    device.requirements2_enabled = requirements2_enabled;
    device.bind_memory2_enabled = bind_memory2_enabled;
    using F = vulkan_features::FeatureFlag;
    const auto flag = [&](F f) { return enabled[static_cast<usize>(f)]; };
    device.robust_buffer_access = flag(F::RobustBufferAccess);
    device.independent_blend = flag(F::IndependentBlend);
    device.dual_src_blend = flag(F::DualSrcBlend);
    device.depth_clamp = flag(F::DepthClamp);
    device.depth_bias_clamp = flag(F::DepthBiasClamp);
    device.multi_viewport = flag(F::MultiViewport);
    device.multi_draw_indirect = flag(F::MultiDrawIndirect);
    device.occlusion_query_precise = flag(F::OcclusionQueryPrecise);
    device.pipeline_statistics_query = flag(F::PipelineStatisticsQuery);
    device.draw_indirect_count = flag(F::DrawIndirectCount);
    device.separate_depth_stencil_layouts = flag(F::SeparateDepthStencilLayouts);
    device.geometry_shader = flag(F::GeometryShader);
    device.tessellation_shader = flag(F::TessellationShader);
    device.depth_bounds = flag(F::DepthBounds);
    device.host_query_reset = flag(F::HostQueryReset);
    device.timeline_semaphore = flag(F::TimelineSemaphore);
    device.buffer_device_address = flag(F::BufferDeviceAddress);
    device.imageless_framebuffer = flag(F::ImagelessFramebuffer);
    device.multiview = flag(F::Multiview);
    device.extensions = std::move(enabled_extensions);
    // Dispatchable objects: the device and its queue carry the device's
    // dispatch key; under a layer chain the queue holds ICD_LOADER_MAGIC until
    // a trampoline returns it (LoaderLayerInterface.md "Creating New
    // Dispatchable Objects"; measured).
    const GuestAddr dispatch = pending ? pending->dispatch : allocate_object(m, 0);
    const GuestAddr device_handle = pending ? pending->object : (dispatch ? allocate_object(m, dispatch) : 0);
    const GuestAddr queue = device_handle
        ? allocate_object(m, pending ? vulkan_layer_layout::icd_loader_magic : dispatch) : 0;
    if (!queue) {
        if (!pending) {
            release_object(device_handle);
            release_object(dispatch);
        }
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    device.queue_handle = queue;
    device.dispatch = dispatch;
    device.layered = pending != nullptr;
    m_devices.emplace(device_handle, device);

    (void)m.write_ptr(out_device, device_handle);
    VITREO_TRACE("[vulkan] vkCreateDevice -> VK_SUCCESS (device=0x%llx)\n",
                 static_cast<unsigned long long>(device_handle));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::destroy_device_core(GuestAddr device_address, bool terminator) {
    // Destroy native presentation objects only after releasing the guest lock.
    std::vector<std::shared_ptr<SwapchainState>> released;
    std::unique_lock lock(m_queue_mutex);
    const u64 device = static_cast<u64>(device_address);
    // VUID-vkDestroyDevice-device-00378: its submitted work has completed.
    wait_queue_idle(lock);
    ++m_object_epoch;
    // Command buffers and pools outliving their device would leave dangling
    // parents; Vulkan requires the app to have destroyed them, but dropping
    // them here keeps our own tables consistent if it did not.
    for (auto it = m_command_buffers.begin(); it != m_command_buffers.end();) {
        if (it->second.device != device) {
            ++it;
            continue;
        }
        release_object(static_cast<GuestAddr>(it->first));
        it = m_command_buffers.erase(it);
    }
    for (auto it = m_command_pools.begin(); it != m_command_pools.end();) {
        it = it->second.device == device ? m_command_pools.erase(it) : std::next(it);
    }
    for (auto it = m_render_passes.begin(); it != m_render_passes.end();) {
        it = it->second.device == device ? m_render_passes.erase(it) : std::next(it);
    }
    for (auto it = m_shader_modules.begin(); it != m_shader_modules.end();) {
        it = it->second.device == device ? m_shader_modules.erase(it) : std::next(it);
    }
    for (auto it = m_pipeline_layouts.begin(); it != m_pipeline_layouts.end();) {
        it = it->second->device == device ? m_pipeline_layouts.erase(it) : std::next(it);
    }
    m_descriptor_pools.for_each([&](auto& pool) {
        if (pool.device == device) discard_pool(pool);
    });
    m_descriptor_layouts.for_each([&](auto& layout) {
        if (layout.device == device) destroy_descriptor_layout(layout);
    });
    std::erase_if(m_samplers, [device](const auto& entry) { return entry.second.device == device; });
    m_buffer_views.erase_if([device](const auto& entry) { return entry.second.device == device; });
    m_update_templates.for_each([&](auto& update) {
        if (update.device == device) destroy_update_template(update);
    });
    for (auto it = m_pipelines.begin(); it != m_pipelines.end();) {
        it = it->second.device == device ? m_pipelines.erase(it) : std::next(it);
    }
    for (auto it = m_pipeline_caches.begin(); it != m_pipeline_caches.end();) {
        it = it->second.device == device ? m_pipeline_caches.erase(it) : std::next(it);
    }
    for (auto it = m_framebuffers.begin(); it != m_framebuffers.end();) {
        it = it->second.device == device ? m_framebuffers.erase(it) : std::next(it);
    }
    std::erase_if(m_fences, [device](const auto& entry) { return entry.second.device == device; });
    std::erase_if(m_semaphores, [device](const auto& entry) { return entry.second.device == device; });
    std::erase_if(m_events, [device](const auto& entry) { return entry.second.device == device; });
    std::erase_if(m_query_pools, [device](const auto& entry) { return entry.second.device == device; });
    for (auto it = m_swapchains.begin(); it != m_swapchains.end();) {
        if (it->second->device != device) { ++it; continue; }
        erase_images(it->second->images);
        released.push_back(std::move(it->second));
        it = m_swapchains.erase(it);
    }
    if (const auto it = m_devices.find(device); it != m_devices.end()) {
        // A layered device's objects belong to its trampoline, which releases
        // them once the whole chain has returned.
        if (!(it->second.layered && terminator)) {
            release_object(static_cast<GuestAddr>(it->second.queue_handle));
            release_object(static_cast<GuestAddr>(device));
            release_object(it->second.dispatch);
        }
        m_devices.erase(it);
    }
    m_fence_changed.notify_all();
    lock.unlock();
    end_orphaned_full_screen();
}

void VulkanManager::terminator_vkGetDeviceQueue(Marshaler& m) {
    write_device_queue(m, m.arg32(1), m.arg32(2), m.arg_ptr(3));
}

void VulkanManager::terminator_vkGetDeviceQueue2(Marshaler& m) {
    namespace layout = vulkan_instance_layout;
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(2);
    if (!output) return;
    (void)m.write_ptr(output, 0);
    if (!info) return;
    const bool wide = m.cpu_is_64bit();
    const auto type = m.memory().read_u32(info + layout::DeviceQueueInfo2_sType(wide));
    const auto chain = m.read_ptr(info + layout::DeviceQueueInfo2_pNext(wide));
    const auto flags = m.memory().read_u32(info + layout::DeviceQueueInfo2_flags(wide));
    const auto family = m.memory().read_u32(info + layout::DeviceQueueInfo2_queueFamilyIndex(wide));
    const auto index = m.memory().read_u32(info + layout::DeviceQueueInfo2_queueIndex(wide));
    if (!type || !chain || !flags || !family || !index || type.value() != layout::DeviceQueueInfo2_type ||
        chain.value() || flags.value()) return;
    write_device_queue(m, family.value(), index.value(), output);
}

void VulkanManager::write_device_queue(Marshaler& m, u32 family, u32 index, GuestAddr output) {
    if (!output) return;
    std::lock_guard lock(m_queue_mutex);
    const auto it = m_devices.find(m.arg_ptr(0));
    (void)m.write_ptr(output, it != m_devices.end() && !family && !index ? it->second.queue_handle : 0);
}

namespace {
namespace layout = vulkan_instance_layout;

u64 non_dispatchable_arg(Marshaler& m, usize index) {
    if (m.cpu_is_64bit()) return m.arg(index);
    return u64{m.arg32(index)} | (u64{m.arg32(index + 1)} << 32);
}
} // namespace

bool VulkanManager::has_device(u64 device) const {
    std::lock_guard lock(m_queue_mutex);
    return m_devices.contains(device);
}



void VulkanManager::impl_vkCreateFence(Marshaler& m) {
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(layout::validation_failed);
    if (!info || !output) return;
    const auto type = m.memory().read_u32(info + layout::FenceCreateInfo_sType(wide));
    const auto next = m.read_ptr(info + layout::FenceCreateInfo_pNext(wide));
    const auto flags = m.memory().read_u32(info + layout::FenceCreateInfo_flags(wide));
    if (!type || !next || !flags || type.value() != layout::FenceCreateInfo_type ||
        (flags.value() & ~layout::fence_signaled_bit)) return;
    // pAllocator: accepted and not called (spec "Memory Allocation").
    // VkExportFenceCreateInfo (core 1.1): vkGetPhysicalDeviceExternalFenceProperties
    // reports no exportable handle type, so handleTypes must be 0
    // (VUID-VkExportFenceCreateInfo-handleTypes-01446). VkExportFenceWin32HandleInfoKHR's
    // extension is not exposed: skipped.
    const bool chain_ok = vulkan_chain::walk(m, next.value(), [&](u32 kind, GuestAddr node) {
        if (kind != layout::ExportFenceCreateInfo_type) return true;
        const auto handles = m.memory().read_u32(node + layout::ExportFenceCreateInfo_handleTypes(wide));
        return handles && handles.value() == 0;
    });
    if (!chain_ok) return;

    std::lock_guard lock(m_queue_mutex.queue);
    const auto device = m.arg_ptr(0);
    if (!m_devices.contains(device)) return;
    const auto fence = allocate_handle();
    if (m.write_u64(output, fence).is_err()) return;
    m_fences.emplace(fence, FenceState{device, (flags.value() & layout::fence_signaled_bit) != 0});
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyFence(Marshaler& m) {
    const auto handle = non_dispatchable_arg(m, 1);
    if (!handle) return;
    std::lock_guard lock(m_queue_mutex.queue);
    const auto fence = m_fences.find(handle);
    if (fence != m_fences.end() && fence->second.device == m.arg_ptr(0) &&
        !fence->second.pending) m_fences.erase(fence);
}

void VulkanManager::impl_vkGetFenceStatus(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex);
    const auto device = m_devices.find(m.arg_ptr(0));
    const auto fence = m_fences.find(non_dispatchable_arg(m, 1));
    m.set_return(layout::validation_failed);
    if (device == m_devices.end() || fence == m_fences.end() ||
        fence->second.device != device->first) return;
    m.set_return(device->second.lost ? layout::device_lost :
                 (fence->second.signaled ? VK_SUCCESS : layout::not_ready));
}

std::vector<u64> VulkanManager::read_fences(Marshaler& m) {
    const u32 count = m.arg32(1);
    const auto pointer = m.arg_ptr(2);
    std::vector<u64> fences;
    if (!pointer || !count) return fences;
    fences.reserve(std::min<usize>(count, m_fences.size()));
    for (u32 i = 0; i < count; ++i) {
        const auto handle = m.memory().read_u64(pointer + sizeof(u64) * i);
        if (!handle) return {};
        const auto fence = m_fences.find(handle.value());
        if (fence == m_fences.end() || fence->second.device != m.arg_ptr(0)) return {};
        fences.push_back(handle.value());
    }
    return fences;
}

void VulkanManager::impl_vkResetFences(Marshaler& m) {
    // Shared: it changes these fences only, which the application
    // synchronizes (vkResetFences, "Host Synchronization").
    std::shared_lock lock(m_queue_mutex);
    const auto fences = read_fences(m);
    m.set_return(layout::validation_failed);
    if (fences.empty() || std::ranges::any_of(fences, [&](u64 fence) {
            return m_fences.at(fence).pending;
        })) return;
    for (const auto fence : fences) m_fences.at(fence).signaled = false;
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkWaitForFences(Marshaler& m) {
    const auto started = std::chrono::steady_clock::now();
    const u64 device = m.arg_ptr(0);
    const auto timeout = non_dispatchable_arg(m, 4);
    const bool wait_all = m.arg32(3) != 0;
    // Shared: it only reads, and a renderer polls here while others record.
    std::shared_lock lock(m_queue_mutex);
    const auto fences = read_fences(m);
    m.set_return(layout::validation_failed);
    if (fences.empty()) return;

    using namespace std::chrono;
    const diagnostics::wait_trace::Reason why(diagnostics::wait_trace::Kind::VkFence, fences.front(),
                                              fence_trace_key(fences.front()));
    for (;;) {
        const auto parent = m_devices.find(device);
        if (parent == m_devices.end() || parent->second.lost) {
            m.set_return(layout::device_lost);
            return;
        }
        usize signaled = 0;
        for (auto handle : fences) {
            const auto fence = m_fences.find(handle);
            if (fence == m_fences.end()) return;
            signaled += fence->second.signaled;
        }
        if (wait_all ? signaled == fences.size() : signaled != 0) {
            m.set_return(VK_SUCCESS);
            return;
        }
        if (timeout == ~u64{0}) {
            m_fence_changed.wait(lock);
            continue;
        }
        const auto elapsed = static_cast<u64>(duration_cast<nanoseconds>(steady_clock::now() - started).count());
        if (elapsed >= timeout) {
            m.set_return(layout::timeout);
            return;
        }
        constexpr auto max_wait = duration_cast<nanoseconds>(hours(1)).count();
        m_fence_changed.wait_for(lock, nanoseconds(std::min(timeout - elapsed, static_cast<u64>(max_wait))));
    }
}


} // namespace vitreo::winapi::vulkan
