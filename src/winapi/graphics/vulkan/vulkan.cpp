// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"
#include "winapi/graphics/vulkan/refusal_log.hpp"
#include "winapi/graphics/vulkan/vulkan_switches.hpp"
#include "winapi/graphics/vulkan/vulkan_in_chain.hpp"
#include "winapi/graphics/vulkan/chain.hpp"
#include "winapi/graphics/vulkan/feature_table.hpp"
#include "winapi/graphics/vulkan/formats.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/command_stdcall.hpp"
#include "winapi/graphics/vulkan/promoted_extensions.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/layer_layout.hpp"

#include "graphics/contracts/backend_device.hpp"
#include "graphics/shaders/spirv_robust_access.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/common/display_device_identity.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <set>
#include <shared_mutex>
#include <string>
#include <span>

namespace vitreo::winapi::inline vulkan {
namespace {

// Vulkan's required core minima. These are within the shared Metal backend's
// compute limits and the same bounds are enforced when creating or dispatching.
constexpr std::array<u32, 3> compute_group_count{65535, 65535, 65535};
constexpr auto compute_group_size = VulkanManager::kComputeGroupSize;
constexpr u32 compute_group_invocations = VulkanManager::kComputeGroupInvocations;
constexpr auto buffer_size_slot = ::vitreo::graphics::MslCompileOptions::default_buffer_size_buffer_index;

bool dynamic_buffer_descriptor(u32 type) {
    namespace l = vulkan_instance_layout;
    return type == l::descriptor_uniform_buffer_dynamic || type == l::descriptor_storage_buffer_dynamic;
}

/// Every entry point vulkan-1.dll exposes. vkGetInstanceProcAddr resolves
/// against this list, so a name absent here returns null - which is the
/// contract: a null return means "this loader does not provide that function",
/// and volk-style loaders handle it by leaving their slot empty rather than
/// crashing. Returning a bogus non-null pointer instead would turn a clean
/// capability check into a jump to garbage.
constexpr const char* VULKAN_ENTRY_POINTS[] = {
    "vkGetPipelineCacheData",
    "vkMergePipelineCaches",
    "vkGetBufferDeviceAddress",
    "vkGetBufferOpaqueCaptureAddress",
    "vkGetDeviceMemoryOpaqueCaptureAddress",
    "vkGetDeviceMemoryCommitment",
    "vkTrimCommandPool",
    "vkGetDeviceGroupPeerMemoryFeatures",
    "vkCmdSetDeviceMask",
    "vkQueueBindSparse",
    "vkCreateSamplerYcbcrConversion",
    "vkDestroySamplerYcbcrConversion",
    "vkGetSemaphoreCounterValue",
    "vkWaitSemaphores",
    "vkSignalSemaphore",
    "vkCmdDispatchBase",
    "vkCreateEvent",
    "vkDestroyEvent",
    "vkGetEventStatus",
    "vkSetEvent",
    "vkResetEvent",
    "vkCmdSetEvent",
    "vkCmdResetEvent",
    "vkCmdWaitEvents",
    "vkCreateQueryPool",
    "vkDestroyQueryPool",
    "vkGetQueryPoolResults",
    "vkResetQueryPool",
    "vkCmdResetQueryPool",
    "vkCmdBeginQuery",
    "vkCmdEndQuery",
    "vkCmdWriteTimestamp",
    "vkCmdCopyQueryPoolResults",
    "vkCmdExecuteCommands",
    "vkCmdBlitImage",
    "vkCmdClearDepthStencilImage",
    "vkCmdClearAttachments",
    "vkCmdResolveImage",
    "vkCmdBindVertexBuffers",
    "vkCmdBindIndexBuffer",
    "vkCmdSetViewport",
    "vkCmdSetScissor",
    "vkCmdSetLineWidth",
    "vkCmdSetDepthBias",
    "vkCmdSetBlendConstants",
    "vkCmdSetDepthBounds",
    "vkCmdSetStencilCompareMask",
    "vkCmdSetStencilWriteMask",
    "vkCmdSetStencilReference",
    "vkCmdDraw",
    "vkCmdDrawIndexed",
    "vkCmdDrawIndirect",
    "vkCmdDrawIndexedIndirect",
    "vkCmdDrawIndirectCount",
    "vkCmdDrawIndexedIndirectCount",
    "vkCreateRenderPass2",
    "vkCmdBeginRenderPass2",
    "vkCmdNextSubpass",
    "vkCmdNextSubpass2",
    "vkCmdEndRenderPass2",
    "vkGetRenderAreaGranularity",
    "vkCreateBufferView",
    "vkDestroyBufferView",
    "vkCreateDescriptorUpdateTemplate",
    "vkDestroyDescriptorUpdateTemplate",
    "vkUpdateDescriptorSetWithTemplate",
    "vkGetDescriptorSetLayoutSupport",
    "vkCreateSampler",
    "vkDestroySampler",
    "vkGetInstanceProcAddr",
    "vkEnumerateInstanceVersion",
    "vkEnumerateInstanceExtensionProperties",
    "vkEnumerateInstanceLayerProperties",
    "vkCreateInstance",
    "vkDestroyInstance",
    "vkEnumeratePhysicalDevices",
    "vkGetPhysicalDeviceProperties",
    "vkGetPhysicalDeviceFeatures",
    "vkGetPhysicalDeviceQueueFamilyProperties",
    "vkGetPhysicalDeviceMemoryProperties",
    "vkEnumerateDeviceExtensionProperties",
    "vkEnumerateDeviceLayerProperties",
    "vkGetPhysicalDeviceFormatProperties",
    "vkGetPhysicalDeviceImageFormatProperties",
    "vkGetPhysicalDeviceSparseImageFormatProperties",
    "vkEnumeratePhysicalDeviceGroups",
    "vkGetPhysicalDeviceExternalBufferProperties",
    "vkGetPhysicalDeviceExternalFenceProperties",
    "vkGetPhysicalDeviceExternalSemaphoreProperties",
    "vkGetPhysicalDeviceFeatures2",
    "vkGetPhysicalDeviceFormatProperties2",
    "vkGetPhysicalDeviceImageFormatProperties2",
    "vkGetPhysicalDeviceMemoryProperties2",
    "vkGetPhysicalDeviceProperties2",
    "vkGetPhysicalDeviceQueueFamilyProperties2",
    "vkGetPhysicalDeviceSparseImageFormatProperties2",
    "vkCreateDevice",
    "vkDestroyDevice",
    "vkGetDeviceProcAddr",
    "vkGetDeviceQueue",
    "vkGetDeviceQueue2",
    "vkDeviceWaitIdle",
    "vkQueueWaitIdle",
    "vkCreateFence",
    "vkDestroyFence",
    "vkGetFenceStatus",
    "vkResetFences",
    "vkWaitForFences",
    "vkCmdPipelineBarrier",
    "vkGetImageSubresourceLayout",
    "vkCreateWin32SurfaceKHR",
    "vkDestroySurfaceKHR",
    "vkGetPhysicalDeviceWin32PresentationSupportKHR",
    "vkGetPhysicalDeviceSurfaceSupportKHR",
    "vkGetPhysicalDeviceSurfaceCapabilitiesKHR",
    "vkGetPhysicalDeviceSurfaceFormatsKHR",
    "vkGetPhysicalDeviceSurfacePresentModesKHR",
    "vkGetPhysicalDeviceSurfacePresentModes2EXT",
    "vkGetDeviceGroupSurfacePresentModes2EXT",
    "vkAcquireFullScreenExclusiveModeEXT",
    "vkReleaseFullScreenExclusiveModeEXT",
    "vkCreateSwapchainKHR",
    "vkDestroySwapchainKHR",
    "vkGetSwapchainImagesKHR",
    "vkAcquireNextImageKHR",
    "vkAcquireNextImage2KHR",
    "vkGetDeviceGroupPresentCapabilitiesKHR",
    "vkGetDeviceGroupSurfacePresentModesKHR",
    "vkGetPhysicalDevicePresentRectanglesKHR",
    "vkQueuePresentKHR",
    "vkCreateSemaphore",
    "vkDestroySemaphore",
    "vkGetPhysicalDeviceFeatures2KHR",
    "vkGetPhysicalDeviceFormatProperties2KHR",
    "vkGetPhysicalDeviceImageFormatProperties2KHR",
    "vkGetPhysicalDeviceMemoryProperties2KHR",
    "vkGetPhysicalDeviceProperties2KHR",
    "vkGetPhysicalDeviceQueueFamilyProperties2KHR",
    "vkGetPhysicalDeviceSparseImageFormatProperties2KHR",
    "vkGetPhysicalDeviceSurfaceCapabilities2KHR",
    "vkGetPhysicalDeviceSurfaceFormats2KHR",
    "vkGetBufferMemoryRequirements2",
    "vkGetBufferMemoryRequirements2KHR",
    "vkGetImageMemoryRequirements2",
    "vkGetImageMemoryRequirements2KHR",
    "vkGetImageSparseMemoryRequirements2",
    "vkGetImageSparseMemoryRequirements",
    "vkGetImageSparseMemoryRequirements2KHR",
    "vkBindBufferMemory2",
    "vkBindBufferMemory2KHR",
    "vkBindImageMemory2",
    "vkBindImageMemory2KHR",
    "vkCmdClearColorImage",
    "vkCmdBeginRenderPass",
    "vkCmdEndRenderPass",
    "vkCmdUpdateBuffer",
    "vkCmdFillBuffer",
    "vkCmdCopyBuffer",
    "vkCmdCopyBufferToImage",
    "vkCmdCopyImage",
    "vkCmdCopyImageToBuffer",
    "vkQueueSubmit",
    "vkCreateCommandPool",
    "vkDestroyCommandPool",
    "vkResetCommandPool",
    "vkAllocateCommandBuffers",
    "vkFreeCommandBuffers",
    "vkBeginCommandBuffer",
    "vkEndCommandBuffer",
    "vkResetCommandBuffer",
    "vkAllocateMemory",
    "vkFreeMemory",
    "vkMapMemory",
    "vkUnmapMemory",
    "vkFlushMappedMemoryRanges",
    "vkInvalidateMappedMemoryRanges",
    "vkCreateBuffer",
    "vkDestroyBuffer",
    "vkGetBufferMemoryRequirements",
    "vkBindBufferMemory",
    "vkCreateImage",
    "vkDestroyImage",
    "vkGetImageMemoryRequirements",
    "vkBindImageMemory",
    "vkCreateImageView",
    "vkDestroyImageView",
    "vkCreateRenderPass",
    "vkDestroyRenderPass",
    "vkCreateShaderModule",
    "vkDestroyShaderModule",
    "vkCreatePipelineLayout",
    "vkDestroyPipelineLayout",
    "vkCreateGraphicsPipelines",
    "vkCreateComputePipelines",
    "vkCmdBindPipeline",
    "vkCmdDispatch",
    "vkCmdDispatchIndirect",
    "vkCmdPushConstants",
    "vkCreateDescriptorSetLayout",
    "vkDestroyDescriptorSetLayout",
    "vkCreateDescriptorPool",
    "vkDestroyDescriptorPool",
    "vkResetDescriptorPool",
    "vkAllocateDescriptorSets",
    "vkFreeDescriptorSets",
    "vkUpdateDescriptorSets",
    "vkCmdBindDescriptorSets",
    "vkDestroyPipeline",
    "vkCreatePipelineCache",
    "vkDestroyPipelineCache",
    "vkCreateFramebuffer",
    "vkDestroyFramebuffer",
    "vkCreateDebugReportCallbackEXT",
    "vkDestroyDebugReportCallbackEXT",
};

[[nodiscard]] bool is_known_entry_point(const std::string& name) {
    for (const char* entry : VULKAN_ENTRY_POINTS) {
        if (name == entry) return true;
    }
    return false;
}

using vulkan_args::read_handle64;

} // namespace

VulkanManager::VulkanManager() = default;
VulkanManager::~VulkanManager() {
    {
        std::lock_guard lock(m_queue_mutex.queue);
        m_queue_stop = true;
    }
    m_fence_changed.notify_all();
    if (m_queue_thread.joinable()) m_queue_thread.join();
    // The retirer drains the operations the worker handed to the backend.
    {
        std::lock_guard lock(m_queue_mutex.queue);
        m_queue_worker_done = true;
    }
    m_fence_changed.notify_all();
    if (m_retire_thread.joinable()) m_retire_thread.join();
}

std::string VulkanManager::backend_device_name() const {
    const std::string name = m_backend ? m_backend->backend_device_name() : std::string{};
    return name.empty() ? std::string("Apple GPU") : name;
}

// =============================================================================
// Loader / instance
// =============================================================================

/// Whether this implementation provides `name` to a vkGet*ProcAddr query on
/// `object`; `name` becomes the command it resolves to (a promoted
/// extension's alias resolves to the core command). Used for the exports
/// (trampolines) and the terminators alike.
bool VulkanManager::resolve_allowed(GuestAddr object, bool instance_query, std::string& name) {
    static const bool diag = switches::vulkan::vulkan_diag.enabled();
    const auto miss = [&](const char* why) {
        if (diag) std::fprintf(stderr, "[vulkan] %s(\"%s\"): %s\n",
                               instance_query ? "vkGetInstanceProcAddr" : "vkGetDeviceProcAddr",
                               name.c_str(), why);
        return false;
    };

    const bool global = name == "vkCreateInstance" ||
        name == "vkEnumerateInstanceVersion" ||
        name == "vkEnumerateInstanceExtensionProperties" ||
        name == "vkEnumerateInstanceLayerProperties";
    const bool gipa = name == "vkGetInstanceProcAddr";
    // These legacy exports are neither advertised nor enabled. Keep them out
    // of dynamic procedure lookup until their extension is implemented.
    const bool extension = name == "vkCreateDebugReportCallbackEXT" ||
                           name == "vkDestroyDebugReportCallbackEXT";
    const bool win32 = name == "vkCreateWin32SurfaceKHR" ||
        name == "vkGetPhysicalDeviceWin32PresentationSupportKHR";
    const bool surface = name == "vkDestroySurfaceKHR" || name.starts_with("vkGetPhysicalDeviceSurface");
    const bool caps2 = name == "vkGetPhysicalDeviceSurfaceCapabilities2KHR" ||
        name == "vkGetPhysicalDeviceSurfaceFormats2KHR";
    const bool properties2 = name == "vkGetPhysicalDeviceFeatures2KHR" ||
        name == "vkGetPhysicalDeviceFormatProperties2KHR" ||
        name == "vkGetPhysicalDeviceImageFormatProperties2KHR" ||
        name == "vkGetPhysicalDeviceMemoryProperties2KHR" ||
        name == "vkGetPhysicalDeviceProperties2KHR" ||
        name == "vkGetPhysicalDeviceQueueFamilyProperties2KHR" ||
        name == "vkGetPhysicalDeviceSparseImageFormatProperties2KHR";
    const bool bind2 = name == "vkBindBufferMemory2KHR" || name == "vkBindImageMemory2KHR";
    const bool requirements2 = name == "vkGetBufferMemoryRequirements2KHR" ||
        name == "vkGetImageMemoryRequirements2KHR" || name == "vkGetImageSparseMemoryRequirements2KHR";
    const bool swapchain_core = name == "vkCreateSwapchainKHR" || name == "vkDestroySwapchainKHR" ||
        name == "vkGetSwapchainImagesKHR" || name == "vkAcquireNextImageKHR" ||
        name == "vkAcquireNextImage2KHR" || name == "vkQueuePresentKHR";
    // VK_KHR_swapchain's Vulkan 1.1 device-group commands (all three take or
    // describe a VkSurfaceKHR).
    const bool swapchain_surface = name == "vkGetDeviceGroupPresentCapabilitiesKHR" ||
        name == "vkGetDeviceGroupSurfacePresentModesKHR" || name == "vkGetPhysicalDevicePresentRectanglesKHR";
    const bool swapchain = swapchain_core || swapchain_surface;
    // VK_EXT_full_screen_exclusive. Its present-mode query is a physical
    // device's, so only the instance query (`surface`) resolves it.
    const bool full_screen = name == "vkAcquireFullScreenExclusiveModeEXT" ||
        name == "vkReleaseFullScreenExclusiveModeEXT" || name == "vkGetDeviceGroupSurfacePresentModes2EXT";
    const bool full_screen_query = name == "vkGetPhysicalDeviceSurfacePresentModes2EXT";
    if (instance_query) {
        std::lock_guard lock(m_instance_mutex);
        const auto it = m_instances.find(object);
        // vkGetInstanceProcAddr (spec table "vkGetInstanceProcAddr behavior"):
        // a valid instance gets "available device extension commands for any
        // physical device of instance" whether or not anything is enabled.
        // The Khronos loader (loader/wsi.c wsi_swapchain_instance_gpa) hands
        // out the VK_KHR_swapchain trampolines unconditionally and gates the
        // three surface-taking device-group commands on VK_KHR_surface.
        const bool allowed = object == 0 ? global || gipa :
            it != m_instances.end() && !global && !extension &&
            (!win32 || it->second.win32_surface_enabled) &&
            (!surface || it->second.surface_enabled) &&
            (!caps2 || it->second.surface_caps2_enabled) &&
            (!properties2 || it->second.properties2_enabled) &&
            (!swapchain_core || wsi_available()) &&
            ((!full_screen && !full_screen_query) || (it->second.surface_enabled && full_screen_available())) &&
            (!swapchain_surface || (it->second.surface_enabled && wsi_available()));
        if (!allowed) return miss("not enabled for this instance");
    } else if (win32 || surface || swapchain || full_screen || properties2 || requirements2 || bind2) {
        std::lock_guard lock(m_queue_mutex);
        const auto it = m_devices.find(object);
        if (it == m_devices.end() ||
            !((swapchain && it->second.swapchain_enabled) ||
              (full_screen && it->second.full_screen_enabled) ||
              (requirements2 && it->second.requirements2_enabled) ||
              (bind2 && it->second.bind_memory2_enabled))) {
            return miss("extension not enabled on this device");
        }
    }

    // A promoted extension's command resolves to the core command when the
    // extension is enabled (device-level: on this device, or on any device
    // through the instance query; instance-level: on this instance).
    if (const auto* alias = vulkan_extensions::find_alias(name)) {
        bool enabled = false;
        if (!alias->device_level) {
            std::lock_guard lock(m_instance_mutex);
            const auto it = m_instances.find(object);
            enabled = instance_query && it != m_instances.end() && it->second.device_group_creation_enabled;
        } else if (instance_query) {
            enabled = object != 0;
        } else {
            std::lock_guard lock(m_queue_mutex);
            const auto it = m_devices.find(object);
            enabled = it != m_devices.end() &&
                      std::ranges::find(it->second.extensions, alias->extension) != it->second.extensions.end();
        }
        if (!enabled) return miss("extension not enabled");
        name = std::string(alias->core);
    }

    // Not an error: the caller is probing for a function this loader does
    // not implement, and null is how Vulkan says so.
    if (!is_known_entry_point(name)) return miss("not implemented");
    return true;
}

void VulkanManager::enumerate_instance_version(Marshaler& m, GuestAddr version_ptr) {
    // VkResult vkEnumerateInstanceVersion(uint32_t* pApiVersion)
    if (version_ptr == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    if (m.write_u32(version_ptr, VK_API_VERSION_1_2).is_err()) {
        m.set_return(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    m.set_return(VK_SUCCESS);
}

namespace {
namespace vk_layout = vulkan_instance_layout;
}

/// vkCreateInstance's own work: the export once no layer is active, the
/// terminator under a chain (`pending`: the objects the trampoline made and
/// the extension names the enabled layers provide). Layer names were checked
/// by the trampoline; the terminator ignores them.
void VulkanManager::create_instance_core(Marshaler& m, GuestAddr info, GuestAddr output,
                                         const PendingObject* pending) {
    namespace layout = vulkan_instance_layout;
    const bool wide = m.cpu_is_64bit();
    m.set_return(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED));
    if (!info || !output) return;

    const auto type = m.memory().read_u32(info + layout::InstanceCreateInfo_sType(wide));
    const auto next = m.read_ptr(info + layout::InstanceCreateInfo_pNext(wide));
    const auto flags = m.memory().read_u32(info + layout::InstanceCreateInfo_flags(wide));
    const auto app = m.read_ptr(info + layout::InstanceCreateInfo_pApplicationInfo(wide));
    const auto layers = m.memory().read_u32(info + layout::InstanceCreateInfo_enabledLayerCount(wide));
    const auto extensions = m.memory().read_u32(info + layout::InstanceCreateInfo_enabledExtensionCount(wide));
    if (!type || !next || !flags || !app || !layers || !extensions ||
        type.value() != layout::InstanceCreateInfo_type) return;

    bool surface_enabled = false, win32_enabled = false;
    bool surface_caps2_enabled = false, properties2_enabled = false, device_group_creation_enabled = false;
    bool portability_enabled = false;
    if (extensions.value()) {
        const auto names = m.read_ptr(info + layout::InstanceCreateInfo_ppEnabledExtensionNames(wide));
        m.set_return(static_cast<u32>(VK_ERROR_EXTENSION_NOT_PRESENT));
        if (!names || !names.value()) return;
        for (u32 i = 0; i < extensions.value(); ++i) {
            const auto address = m.read_ptr(names.value() + u64{i} * (wide ? 8 : 4));
            if (!address || !address.value()) return;
            const auto name = m.read_ansi_string(address.value(), 256);
            if (!name) return;
            // An enabled layer's extension is the layer's to implement.
            if (pending && std::ranges::find(pending->layer_extensions, name.value()) !=
                               pending->layer_extensions.end()) continue;
            if (name.value() == "VK_KHR_get_physical_device_properties2") properties2_enabled = true;
            else if (name.value() == "VK_KHR_device_group_creation") device_group_creation_enabled = true;
            else if (name.value() == "VK_KHR_portability_enumeration") portability_enabled = true;
            else if (!wsi_available()) return;
            else if (name.value() == "VK_KHR_surface") surface_enabled = true;
            else if (name.value() == "VK_KHR_win32_surface") win32_enabled = true;
            else if (name.value() == "VK_KHR_get_surface_capabilities2") surface_caps2_enabled = true;
            else return;
        }
        if ((win32_enabled || surface_caps2_enabled) && !surface_enabled) return;
    }
    // flags: ENUMERATE_PORTABILITY needs VK_KHR_portability_enumeration
    // (VUID-VkInstanceCreateInfo-flags-06559); no portability-subset device is
    // enumerated, so it changes nothing. Other bits are reserved.
    if ((flags.value() & ~layout::instance_create_enumerate_portability) ||
        ((flags.value() & layout::instance_create_enumerate_portability) && !portability_enabled)) return;
    // pNext: every structure VkInstanceCreateInfo may chain (debug report/utils,
    // validation features/flags, direct driver loading, layer settings, Metal
    // objects) belongs to an extension this instance does not expose: skipped
    // ("Valid Usage for Structure Pointer Chains"). Under a layer chain the
    // loader's VkLayerInstanceCreateInfo nodes lead it, several of one sType.
    if (!vulkan_chain::walk(m, next.value(), [](u32, GuestAddr) { return true; },
                            {vulkan_layer_layout::loader_instance_create_info_type})) return;
    // pAllocator: accepted and not called (spec "Memory Allocation").

    u32 version = layout::api_version_1_0;
    if (app.value() != 0) {
        const GuestAddr address = app.value();
        const auto app_type = m.memory().read_u32(address + layout::ApplicationInfo_sType(wide));
        const auto app_next = m.read_ptr(address + layout::ApplicationInfo_pNext(wide));
        const auto requested = m.memory().read_u32(address + layout::ApplicationInfo_apiVersion(wide));
        if (!app_type || app_type.value() != layout::ApplicationInfo_type ||
            !app_next || app_next.value() != 0 || !requested) return;
        // Application and engine names and versions are optional hints. This
        // implementation uses no application- or engine-specific policy.
        if (requested.value() != 0) {
            if ((requested.value() >> 29) != 0) {
                m.set_return(static_cast<u32>(VK_ERROR_INCOMPATIBLE_DRIVER));
                return;
            }
            version = std::min(requested.value() & ~0xfffu, VK_API_VERSION_1_2);
        }
    }

    // Dispatchable handles are guest objects whose first pointer is the
    // dispatch key shared by the instance and its physical device
    // (LoaderDriverInterface.md "Driver Dispatchable Object Creation"; the
    // loader's key replaces ICD_LOADER_MAGIC before anyone sees them).
    GuestAddr dispatch = pending ? pending->dispatch : 0, instance = pending ? pending->object : 0,
              physical = pending ? pending->second : 0;
    if (!pending) {
        dispatch = allocate_object(m, 0);
        instance = dispatch ? allocate_object(m, dispatch) : 0;
        physical = instance ? allocate_object(m, dispatch) : 0;
        if (!physical) {
            release_object(instance);
            release_object(dispatch);
            m.set_return(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY));
            return;
        }
    }
    std::lock_guard lock(m_instance_mutex);
    if (m.write_ptr(output, instance).is_err()) {
        if (!pending) {
            release_object(physical);
            release_object(instance);
            release_object(dispatch);
        }
        return;
    }
    InstanceState state{physical, version, surface_enabled, win32_enabled, surface_caps2_enabled,
                        properties2_enabled, device_group_creation_enabled};
    state.dispatch = dispatch;
    state.layered = pending != nullptr;
    m_instances.emplace(instance, state);
    VITREO_TRACE("[vulkan] vkCreateInstance -> VK_SUCCESS (instance=0x%llx)\n",
                 static_cast<unsigned long long>(instance));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkCreateWin32SurfaceKHR(Marshaler& m) {
    namespace layout = vulkan_instance_layout;
    const auto instance = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(layout::validation_failed);
    if (!info || !output) return;
    const auto type = m.memory().read_u32(info + layout::Win32SurfaceCreateInfoKHR_sType(wide));
    const auto next = m.read_ptr(info + layout::Win32SurfaceCreateInfoKHR_pNext(wide));
    const auto flags = m.memory().read_u32(info + layout::Win32SurfaceCreateInfoKHR_flags(wide));
    const auto module = m.read_ptr(info + layout::Win32SurfaceCreateInfoKHR_hinstance(wide));
    const auto hwnd = m.read_ptr(info + layout::Win32SurfaceCreateInfoKHR_hwnd(wide));
    if (!type || !next || !flags || !module || !hwnd ||
        type.value() != layout::Win32SurfaceCreateInfoKHR_type ||
        next.value() || flags.value() || !module.value() || !hwnd.value()) return;

    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").

    // The window model owns validity; never acquire its lock while holding
    // the Vulkan instance mutex. A window removed during creation leaves an
    // expired lifetime, never a surface attached to a reused HWND.
    if (!m_drawable_lifetime) return;
    auto lifetime = m_drawable_lifetime(hwnd.value());
    std::lock_guard lock(m_instance_mutex);
    const auto parent = m_instances.find(instance);
    if (parent == m_instances.end() || lifetime.expired() ||
        (wsi_available() && !parent->second.win32_surface_enabled)) return;
    if (!m_next_surface_handle) {
        m.set_return(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    const u64 surface = m_next_surface_handle;
    if (m.write_u64(output, surface).is_err()) return;
    m_surfaces.emplace(surface, SurfaceState{instance, hwnd.value(), std::move(lifetime)});
    ++m_next_surface_handle;
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroySurfaceKHR(Marshaler& m) {
    const bool wide = m.cpu_is_64bit();
    const u64 surface = wide ? m.arg(1)
        : u64{m.arg32(1)} | (u64{m.arg32(2)} << 32);
    if (!surface) return;  // pAllocator: not called
    std::lock_guard lock(m_instance_mutex);
    const auto it = m_surfaces.find(surface);
    if (it != m_surfaces.end() && it->second.instance == m.arg_ptr(0)) {
        m_surfaces.erase(it);
    }
}

void VulkanManager::impl_vkGetPhysicalDeviceWin32PresentationSupportKHR(Marshaler& m) {
    m.set_return(m.arg32(1) == 0 && wsi_available() && owns_physical_device(m.arg_ptr(0)));
}

void VulkanManager::impl_vkGetPhysicalDeviceSurfaceSupportKHR(Marshaler& m) {
    namespace layout = vulkan_instance_layout;
    const bool wide = m.cpu_is_64bit();
    const u64 surface = wide ? m.arg(2)
        : u64{m.arg32(2)} | (u64{m.arg32(3)} << 32);
    const auto output = m.arg_ptr(wide ? 3 : 4);
    m.set_return(layout::validation_failed);
    if (m.arg32(1) != 0 || !output) return;
    std::lock_guard lock(m_instance_mutex);
    const auto it = m_surfaces.find(surface);
    if (it == m_surfaces.end()) return;
    const auto owner = m_instances.find(it->second.instance);
    if (owner == m_instances.end() || owner->second.physical_device != m.arg_ptr(0)) return;
    if (it->second.window_lifetime.expired()) {
        m.set_return(layout::surface_lost);
        return;
    }
    if (m.write_u32(output, wsi_available()).is_ok()) m.set_return(VK_SUCCESS);
}

GuestAddr VulkanManager::physical_device_for_instance(GuestAddr instance) {
    std::lock_guard lock(m_instance_mutex);
    const auto it = m_instances.find(instance);
    return it == m_instances.end() ? 0 : it->second.physical_device;
}

bool VulkanManager::owns_physical_device(GuestAddr physical_device) {
    std::lock_guard lock(m_instance_mutex);
    return std::ranges::any_of(m_instances, [physical_device](const auto& pair) {
        return pair.second.physical_device == physical_device;
    });
}

// =============================================================================
// Physical device
// =============================================================================

void VulkanManager::impl_vkEnumeratePhysicalDevices(Marshaler& m) {
    // VkResult vkEnumeratePhysicalDevices(VkInstance, uint32_t*, VkPhysicalDevice*)
    const GuestAddr physical_device = physical_device_for_instance(m.arg_ptr(0));
    if (physical_device == 0) {
        m.set_return(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED));
        return;
    }
    const GuestAddr count_ptr = m.arg_ptr(1);
    const GuestAddr devices_ptr = m.arg_ptr(2);
    if (count_ptr == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }

    // Exactly one device: the Metal GPU this process is already running on.
    constexpr u32 DEVICE_COUNT = 1;
    if (devices_ptr == 0) {
        (void)m.write_u32(count_ptr, DEVICE_COUNT);
        m.set_return(VK_SUCCESS);
        return;
    }

    const auto capacity = m.memory().read_u32(count_ptr);
    if (capacity.is_err() || capacity.value() < DEVICE_COUNT) {
        (void)m.write_u32(count_ptr, 0);
        m.set_return(VK_INCOMPLETE);
        return;
    }
    (void)m.write_ptr(devices_ptr, physical_device);
    (void)m.write_u32(count_ptr, DEVICE_COUNT);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkGetPhysicalDeviceProperties(Marshaler& m) {
    // void vkGetPhysicalDeviceProperties(VkPhysicalDevice,
    //                                    VkPhysicalDeviceProperties*)
    const GuestAddr props = m.arg_ptr(1);
    if (props == 0) return;
    write_physical_device_properties(m, props);
}

void VulkanManager::write_physical_device_properties(
    Marshaler& m, GuestAddr props) const {
    // Zero the whole struct first: limits are left at zero deliberately until
    // the device path can report values it actually enforces. A caller that
    // checks a limit gets an obviously-unusable zero rather than an invented
    // number it might size allocations against.
    std::vector<u8> zeroed(vulkan_instance_layout::PhysicalDeviceProperties_size(m.cpu_is_64bit()), 0);
    (void)m.memory().write_bytes(props, zeroed.data(), zeroed.size());

    (void)m.write_u32(props + VK_PDP_OFFSET_API_VERSION, VK_API_VERSION_1_2);
    namespace layout = vulkan_instance_layout;
    const bool wide = m.cpu_is_64bit();
    const auto limits = props + layout::PhysicalDeviceProperties_limits(wide);
    if (m_backend && m_backend->available()) write_physical_device_limits(m, limits);
    const auto uuid = pipeline_cache_uuid();
    (void)m.memory().write_bytes(props + layout::PhysicalDeviceProperties_pipelineCacheUUID(wide),
                                 reinterpret_cast<const Byte*>(uuid.data()), uuid.size());
    // The same configured adapter identity DXGI/D3D9/DDraw report. Vulkan's
    // vendorID is a PCI vendor ID when the device is a PCI device, so a
    // capsule that asserts a PCI identity must see it here too.
    const auto identity = display_device_identity::resolved_pci_identity();
    (void)m.write_u32(props + VK_PDP_OFFSET_DRIVER_VERSION, 1);
    (void)m.write_u32(props + VK_PDP_OFFSET_VENDOR_ID,
                      identity.vendor_id != 0 ? identity.vendor_id
                                              : VK_VENDOR_ID_APPLE);
    (void)m.write_u32(props + VK_PDP_OFFSET_DEVICE_ID, identity.device_id);
    // The discrete-class profile DXGI reports for the same adapter. The
    // memory heaps follow it (write_physical_device_memory_properties): on an
    // integrated GPU an application may treat all memory as equal and put its
    // render targets in CPU-visible storage, which costs Metal their
    // compression.
    (void)m.write_u32(props + VK_PDP_OFFSET_DEVICE_TYPE,
                      VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);

    const std::string name =
        display_device_identity::adapter_identity().description.value_or(
            backend_device_name());
    const usize name_bytes =
        std::min<usize>(name.size(), VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1);
    (void)m.memory().write_bytes(props + VK_PDP_OFFSET_DEVICE_NAME,
                                 reinterpret_cast<const Byte*>(name.data()),
                                 name_bytes);
    (void)m.write_u8(props + VK_PDP_OFFSET_DEVICE_NAME + name_bytes, 0);

    VITREO_TRACE("[vulkan] vkGetPhysicalDeviceProperties -> \"%s\"\n", name.c_str());
}

void VulkanManager::write_physical_device_limits(Marshaler& m, GuestAddr limits) const {
    // VkPhysicalDeviceLimits (Vulkan spec "Limits"): each value is one this
    // implementation enforces or the Metal backend provides, never below the
    // spec's required minimum.
    namespace layout = vulkan_instance_layout;
    const bool wide = m.cpu_is_64bit();
    const auto u32_at = [&](layout::Offset offset, u32 value) { (void)m.write_u32(limits + offset(wide), value); };
    const auto u64_at = [&](layout::Offset offset, u64 value) { (void)m.write_u64(limits + offset(wide), value); };
    const auto f32_at = [&](layout::Offset offset, float value) {
        (void)m.write_u32(limits + offset(wide), std::bit_cast<u32>(value));
    };
    const auto triple = [&](layout::Offset offset, const std::array<u32, 3>& values) {
        for (usize i = 0; i < 3; ++i) (void)m.write_u32(limits + offset(wide) + i * 4, values[i]);
    };
    const auto pair_f = [&](layout::Offset offset, float a, float b) {
        (void)m.write_u32(limits + offset(wide), std::bit_cast<u32>(a));
        (void)m.write_u32(limits + offset(wide) + 4, std::bit_cast<u32>(b));
    };
    const u32 dimension = m_backend->max_texture_size();
    // Sample counts the backend supports for attachments and sampling.
    u32 samples = 0;
    for (const u32 count : {1u, 2u, 4u, 8u}) {
        if (count == 1 || m_backend->supports_texture_sample_count(count)) samples |= count;
    }
    // Descriptor counts: a set is one argument buffer of up to 2^20 slots
    // (descriptors.cpp); per stage, the Apple GPU argument-buffer tier 2
    // limits (500,000 buffers and textures, 1,024 samplers).
    constexpr u32 kResources = 500000, kSamplers = 1024;
    u32_at(layout::PhysicalDeviceLimits_maxImageDimension1D, dimension);
    u32_at(layout::PhysicalDeviceLimits_maxImageDimension2D, dimension);
    u32_at(layout::PhysicalDeviceLimits_maxImageDimension3D, 2048);
    u32_at(layout::PhysicalDeviceLimits_maxImageDimensionCube, dimension);
    u32_at(layout::PhysicalDeviceLimits_maxImageArrayLayers, 2048);
    u32_at(layout::PhysicalDeviceLimits_maxTexelBufferElements, static_cast<u32>(kMaxTexelBufferElements));
    u32_at(layout::PhysicalDeviceLimits_maxUniformBufferRange, static_cast<u32>(kMaxUniformDescriptorRange));
    u32_at(layout::PhysicalDeviceLimits_maxStorageBufferRange, static_cast<u32>(storage_descriptor_range()));
    u32_at(layout::PhysicalDeviceLimits_maxPushConstantsSize, max_push_constants);
    u32_at(layout::PhysicalDeviceLimits_maxMemoryAllocationCount, 1u << 20);
    u32_at(layout::PhysicalDeviceLimits_maxSamplerAllocationCount, 64000);
    u64_at(layout::PhysicalDeviceLimits_bufferImageGranularity, 1);
    u64_at(layout::PhysicalDeviceLimits_sparseAddressSpaceSize, 0);
    u32_at(layout::PhysicalDeviceLimits_maxBoundDescriptorSets, max_bound_descriptor_sets);
    u32_at(layout::PhysicalDeviceLimits_maxPerStageDescriptorSamplers, kSamplers);
    u32_at(layout::PhysicalDeviceLimits_maxPerStageDescriptorUniformBuffers, kResources);
    u32_at(layout::PhysicalDeviceLimits_maxPerStageDescriptorStorageBuffers, kResources);
    u32_at(layout::PhysicalDeviceLimits_maxPerStageDescriptorSampledImages, kResources);
    u32_at(layout::PhysicalDeviceLimits_maxPerStageDescriptorStorageImages, kResources);
    u32_at(layout::PhysicalDeviceLimits_maxPerStageDescriptorInputAttachments, 8);
    u32_at(layout::PhysicalDeviceLimits_maxPerStageResources, kResources);
    u32_at(layout::PhysicalDeviceLimits_maxDescriptorSetSamplers, kSamplers);
    u32_at(layout::PhysicalDeviceLimits_maxDescriptorSetUniformBuffers, kResources);
    u32_at(layout::PhysicalDeviceLimits_maxDescriptorSetUniformBuffersDynamic, 64);
    u32_at(layout::PhysicalDeviceLimits_maxDescriptorSetStorageBuffers, kResources);
    u32_at(layout::PhysicalDeviceLimits_maxDescriptorSetStorageBuffersDynamic, 64);
    u32_at(layout::PhysicalDeviceLimits_maxDescriptorSetSampledImages, kResources);
    u32_at(layout::PhysicalDeviceLimits_maxDescriptorSetStorageImages, kResources);
    u32_at(layout::PhysicalDeviceLimits_maxDescriptorSetInputAttachments, 8);
    u32_at(layout::PhysicalDeviceLimits_maxVertexInputAttributes, kMaxVertexAttributes);
    u32_at(layout::PhysicalDeviceLimits_maxVertexInputBindings, kMaxVertexBindings);
    u32_at(layout::PhysicalDeviceLimits_maxVertexInputAttributeOffset, 2047);
    u32_at(layout::PhysicalDeviceLimits_maxVertexInputBindingStride, 2048);
    // Metal: 124 scalar vertex outputs / fragment inputs (31 vectors).
    u32_at(layout::PhysicalDeviceLimits_maxVertexOutputComponents, 124);
    u32_at(layout::PhysicalDeviceLimits_maxFragmentInputComponents, 124);
    // Geometry shaders (geometry.cpp): an Invocations count up to the
    // spec's 32, OutputVertices up to 256; a record carries every Location
    // a vertex output can use, and pass C's outputs are vertex outputs.
    // Total output components: the spec's minimum.
    u32_at(layout::PhysicalDeviceLimits_maxGeometryShaderInvocations, 32);
    u32_at(layout::PhysicalDeviceLimits_maxGeometryInputComponents, 124);
    u32_at(layout::PhysicalDeviceLimits_maxGeometryOutputComponents, 124);
    u32_at(layout::PhysicalDeviceLimits_maxGeometryOutputVertices, 256);
    u32_at(layout::PhysicalDeviceLimits_maxGeometryTotalOutputComponents, 1024);
    // Tessellation shaders (tessellation.cpp): Metal's tessellator and the
    // compute one both divide an edge into up to 64 segments; records carry
    // every Location a vertex output can use, 32 of them a patch, and 30
    // per-patch vectors beside them.
    u32_at(layout::PhysicalDeviceLimits_maxTessellationGenerationLevel, 64);
    u32_at(layout::PhysicalDeviceLimits_maxTessellationPatchSize, kMaxPatchControlPoints);
    u32_at(layout::PhysicalDeviceLimits_maxTessellationControlPerVertexInputComponents, 124);
    u32_at(layout::PhysicalDeviceLimits_maxTessellationControlPerVertexOutputComponents, 124);
    u32_at(layout::PhysicalDeviceLimits_maxTessellationControlPerPatchOutputComponents, 120);
    u32_at(layout::PhysicalDeviceLimits_maxTessellationControlTotalOutputComponents,
           kMaxPatchControlPoints * 124 + 120);
    u32_at(layout::PhysicalDeviceLimits_maxTessellationEvaluationInputComponents, 124);
    u32_at(layout::PhysicalDeviceLimits_maxTessellationEvaluationOutputComponents, 124);
    u32_at(layout::PhysicalDeviceLimits_maxFragmentOutputAttachments, 8);
    u32_at(layout::PhysicalDeviceLimits_maxFragmentDualSrcAttachments, 1);
    u32_at(layout::PhysicalDeviceLimits_maxFragmentCombinedOutputResources, kResources);
    // The Metal device's threadgroup memory (Apple GPUs: 32 KiB), or the
    // spec's minimum (16384) when the backend cannot say.
    const u32 shared_memory = m_backend->max_threadgroup_memory_length();
    u32_at(layout::PhysicalDeviceLimits_maxComputeSharedMemorySize, std::max(shared_memory, 16384u));
    triple(layout::PhysicalDeviceLimits_maxComputeWorkGroupCount, compute_group_count);
    u32_at(layout::PhysicalDeviceLimits_maxComputeWorkGroupInvocations, kComputeGroupInvocations);
    triple(layout::PhysicalDeviceLimits_maxComputeWorkGroupSize, kComputeGroupSize);
    u32_at(layout::PhysicalDeviceLimits_subPixelPrecisionBits, 4);
    u32_at(layout::PhysicalDeviceLimits_subTexelPrecisionBits, 4);
    u32_at(layout::PhysicalDeviceLimits_mipmapPrecisionBits, 4);
    u32_at(layout::PhysicalDeviceLimits_maxDrawIndexedIndexValue, ~0u);
    u32_at(layout::PhysicalDeviceLimits_maxDrawIndirectCount, 1u << 30);
    f32_at(layout::PhysicalDeviceLimits_maxSamplerLodBias, 16.0f);
    f32_at(layout::PhysicalDeviceLimits_maxSamplerAnisotropy, 16.0f);
    u32_at(layout::PhysicalDeviceLimits_maxViewports, kMaxViewports);
    (void)m.write_u32(limits + layout::PhysicalDeviceLimits_maxViewportDimensions(wide), dimension);
    (void)m.write_u32(limits + layout::PhysicalDeviceLimits_maxViewportDimensions(wide) + 4, dimension);
    pair_f(layout::PhysicalDeviceLimits_viewportBoundsRange, -32768.0f, 32767.0f);
    u32_at(layout::PhysicalDeviceLimits_viewportSubPixelBits, 0);
    (void)m.write_ptr(limits + layout::PhysicalDeviceLimits_minMemoryMapAlignment(wide), 64);
    u64_at(layout::PhysicalDeviceLimits_minTexelBufferOffsetAlignment, kTexelBufferOffsetAlignment);
    u64_at(layout::PhysicalDeviceLimits_minUniformBufferOffsetAlignment, kDescriptorBufferOffsetAlignment);
    u64_at(layout::PhysicalDeviceLimits_minStorageBufferOffsetAlignment, kDescriptorBufferOffsetAlignment);
    (void)m.write_u32(limits + layout::PhysicalDeviceLimits_minTexelOffset(wide), static_cast<u32>(-8));
    u32_at(layout::PhysicalDeviceLimits_maxTexelOffset, 7);
    (void)m.write_u32(limits + layout::PhysicalDeviceLimits_minTexelGatherOffset(wide), static_cast<u32>(-8));
    u32_at(layout::PhysicalDeviceLimits_maxTexelGatherOffset, 7);
    f32_at(layout::PhysicalDeviceLimits_minInterpolationOffset, -0.5f);
    f32_at(layout::PhysicalDeviceLimits_maxInterpolationOffset, 0.4375f);
    u32_at(layout::PhysicalDeviceLimits_subPixelInterpolationOffsetBits, 4);
    u32_at(layout::PhysicalDeviceLimits_maxFramebufferWidth, dimension);
    u32_at(layout::PhysicalDeviceLimits_maxFramebufferHeight, dimension);
    u32_at(layout::PhysicalDeviceLimits_maxFramebufferLayers, 2048);
    u32_at(layout::PhysicalDeviceLimits_framebufferColorSampleCounts, samples);
    u32_at(layout::PhysicalDeviceLimits_framebufferDepthSampleCounts, samples);
    u32_at(layout::PhysicalDeviceLimits_framebufferStencilSampleCounts, samples);
    u32_at(layout::PhysicalDeviceLimits_framebufferNoAttachmentsSampleCounts, samples);
    u32_at(layout::PhysicalDeviceLimits_maxColorAttachments, 8);
    u32_at(layout::PhysicalDeviceLimits_sampledImageColorSampleCounts, samples);
    u32_at(layout::PhysicalDeviceLimits_sampledImageIntegerSampleCounts, samples);
    u32_at(layout::PhysicalDeviceLimits_sampledImageDepthSampleCounts, samples);
    u32_at(layout::PhysicalDeviceLimits_sampledImageStencilSampleCounts, samples);
    u32_at(layout::PhysicalDeviceLimits_storageImageSampleCounts, 1);
    u32_at(layout::PhysicalDeviceLimits_maxSampleMaskWords, 1);
    // Timestamps are nanoseconds (GraphicsBackendDevice::record_timestamp).
    u32_at(layout::PhysicalDeviceLimits_timestampComputeAndGraphics, 1);
    f32_at(layout::PhysicalDeviceLimits_timestampPeriod, 1.0f);
    u32_at(layout::PhysicalDeviceLimits_maxClipDistances, 8);
    u32_at(layout::PhysicalDeviceLimits_maxCullDistances, 8);
    u32_at(layout::PhysicalDeviceLimits_maxCombinedClipAndCullDistances, 8);
    u32_at(layout::PhysicalDeviceLimits_discreteQueuePriorities, 2);
    pair_f(layout::PhysicalDeviceLimits_pointSizeRange, 1.0f, 511.0f);
    pair_f(layout::PhysicalDeviceLimits_lineWidthRange, 1.0f, 1.0f);
    f32_at(layout::PhysicalDeviceLimits_pointSizeGranularity, 0.0f);
    f32_at(layout::PhysicalDeviceLimits_lineWidthGranularity, 0.0f);
    u32_at(layout::PhysicalDeviceLimits_strictLines, 0);
    u32_at(layout::PhysicalDeviceLimits_standardSampleLocations, 1);
    u64_at(layout::PhysicalDeviceLimits_optimalBufferCopyOffsetAlignment, 256);
    u64_at(layout::PhysicalDeviceLimits_optimalBufferCopyRowPitchAlignment, 256);
    u64_at(layout::PhysicalDeviceLimits_nonCoherentAtomSize, 64);
}

void VulkanManager::impl_vkGetPhysicalDeviceFeatures(Marshaler& m) {
    // VkPhysicalDeviceFeatures is 55 VkBool32s. All false: no feature can be
    // promised before a logical device can be created to exercise it.
    const GuestAddr features = m.arg_ptr(1);
    if (features == 0) return;
    write_physical_device_features(m, features);
}

void VulkanManager::write_physical_device_features(
    Marshaler& m, GuestAddr features) const {
    write_feature_struct(m, features, vulkan_features::core);
}

void VulkanManager::write_feature_struct(Marshaler& m, GuestAddr base,
                                         const vulkan_features::FeatureStruct& entry) const {
    const bool wide = m.cpu_is_64bit();
    for (u32 offset = entry.first(wide); offset < vulkan_features::end(entry, wide); offset += sizeof(u32)) {
        (void)m.write_u32(base + offset, vulkan_features::supported(entry, offset, wide) ? 1u : 0u);
    }
}

void VulkanManager::impl_vkGetPhysicalDeviceQueueFamilyProperties(Marshaler& m) {
    // void vkGetPhysicalDeviceQueueFamilyProperties(
    //     VkPhysicalDevice, uint32_t* pCount, VkQueueFamilyProperties*)
    //
    // VkQueueFamilyProperties { VkQueueFlags flags; uint32_t queueCount;
    //   uint32_t timestampValidBits; VkExtent3D minImageTransferGranularity; }
    // = 6 x uint32 = 24 bytes, same on both bitnesses.
    const GuestAddr count_ptr = m.arg_ptr(1);
    const GuestAddr props_ptr = m.arg_ptr(2);
    if (count_ptr == 0) return;

    constexpr u32 FAMILY_COUNT = 1;
    if (props_ptr == 0) {
        (void)m.write_u32(count_ptr, FAMILY_COUNT);
        return;
    }
    const auto capacity = m.memory().read_u32(count_ptr);
    if (capacity.is_err() || capacity.value() < FAMILY_COUNT) {
        (void)m.write_u32(count_ptr, 0);
        return;
    }

    write_queue_family_properties(m, props_ptr);
    (void)m.write_u32(count_ptr, FAMILY_COUNT);
}

void VulkanManager::write_queue_family_properties(
    Marshaler& m, GuestAddr props) const {
    // Metal exposes one command queue that serves graphics, compute and blit,
    // so one combined family is the accurate mapping.
    (void)m.write_u32(props + 0,
                      VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT |
                          VK_QUEUE_TRANSFER_BIT);
    (void)m.write_u32(props + 4, 1);   // queueCount
    (void)m.write_u32(props + 8, 64);  // timestampValidBits: nanosecond GPU timestamps
    (void)m.write_u32(props + 12, 1);  // minImageTransferGranularity.width
    (void)m.write_u32(props + 16, 1);  // .height
    (void)m.write_u32(props + 20, 1);  // .depth
}

void VulkanManager::impl_vkGetPhysicalDeviceMemoryProperties(Marshaler& m) {
    // VkPhysicalDeviceMemoryProperties {
    //   uint32_t memoryTypeCount;
    //   VkMemoryType memoryTypes[32];   // { flags, heapIndex } = 8 bytes each
    //   uint32_t memoryHeapCount;
    //   VkMemoryHeap memoryHeaps[16];   // { VkDeviceSize size, flags } = 16 bytes
    // }
    // VkMemoryHeap contains a VkDeviceSize (always 64-bit) followed by flags,
    // so it is 8-byte aligned and 16 bytes wide on both bitnesses.
    const GuestAddr props = m.arg_ptr(1);
    if (props == 0) return;
    write_physical_device_memory_properties(m, props);
}


std::vector<std::pair<std::string, u32>> VulkanManager::device_extension_list() const {
    std::vector<std::pair<std::string, u32>> list{
        {"VK_KHR_get_memory_requirements2", vk_layout::requirements2_spec},
        {"VK_KHR_bind_memory2", vk_layout::bind_memory2_spec},
        {"VK_KHR_dedicated_allocation", vk_layout::dedicated_allocation_spec},
        // Core in Vulkan 1.1, which this device reports; it adds no commands.
        {"VK_KHR_maintenance2", vk_layout::maintenance2_spec},
        // SPIRV-Cross lowers scalar-offset blocks to packed MSL members.
        {"VK_EXT_scalar_block_layout", vk_layout::scalar_block_layout_spec},
    };
    // Promoted to 1.1/1.2 and implemented by the core functionality
    // (promoted_extensions.hpp).
    for (const auto& extension : vulkan_extensions::kPromotedDevice) list.emplace_back(extension.name, extension.spec);
    if (wsi_available()) list.emplace_back("VK_KHR_swapchain", vk_layout::swapchain_spec);
    if (full_screen_available()) {
        list.emplace_back("VK_EXT_full_screen_exclusive", vk_layout::full_screen_exclusive_spec);
    }
    return list;
}

void VulkanManager::impl_vkGetPhysicalDeviceFormatProperties(Marshaler& m) {
    if (m.arg_ptr(2) && owns_physical_device(m.arg_ptr(0))) {
        write_format_properties(m, m.arg32(1), m.arg_ptr(2));
    }
}

void VulkanManager::impl_vkGetPhysicalDeviceImageFormatProperties(Marshaler& m) {
    m.set_return(vulkan_instance_layout::validation_failed);
    if (!m.arg_ptr(6) || !owns_physical_device(m.arg_ptr(0))) return;
    m.set_return(write_image_format_properties(m, m.arg_ptr(6), m.arg32(1),
                                              m.arg32(2), m.arg32(3), m.arg32(4), m.arg32(5)));
}

void VulkanManager::impl_vkGetPhysicalDeviceSparseImageFormatProperties(
    Marshaler& m) {
    const GuestAddr count_ptr = m.arg_ptr(6);
    if (count_ptr != 0) (void)m.write_u32(count_ptr, 0);
}

void VulkanManager::impl_vkEnumeratePhysicalDeviceGroups(Marshaler& m) {
    const GuestAddr count_ptr = m.arg_ptr(1);
    const GuestAddr groups_ptr = m.arg_ptr(2);
    const bool is64 = m.cpu_is_64bit();
    const GuestAddr count_offset = is64 ? 16 : 8;
    const GuestAddr devices_offset = is64 ? 24 : 12;
    const GuestAddr subset_offset = is64 ? 280 : 140;
    static const bool diag = switches::vulkan::vulkan_diag.enabled();
    const auto report = [&](int result, u32 capacity, bool capacity_read,
                            bool count_written, bool group_count_written,
                            bool device_written, bool subset_written) {
        if (!diag) return;
        const auto count = m.memory().read_u32(count_ptr);
        const auto group_count = m.memory().read_u32(groups_ptr + count_offset);
        const auto device = m.read_ptr(groups_ptr + devices_offset);
        const auto subset = m.memory().read_u32(groups_ptr + subset_offset);
        std::fprintf(stderr,
            "[vulkan] vkEnumeratePhysicalDeviceGroups instance=0x%llx "
            "count_ptr=0x%llx groups_ptr=0x%llx capacity=%u capacity_read=%d "
            "result=%d writes(count,group_count,device,subset)=%d,%d,%d,%d "
            "post(count,group_count,device,subset)=%lld,%lld,0x%llx,%lld\n",
            static_cast<unsigned long long>(m.arg_ptr(0)),
            static_cast<unsigned long long>(count_ptr),
            static_cast<unsigned long long>(groups_ptr), capacity, capacity_read,
            result, count_written, group_count_written, device_written, subset_written,
            count_ptr && count.is_ok() ? static_cast<long long>(count.value()) : -1,
            groups_ptr && group_count.is_ok() ? static_cast<long long>(group_count.value()) : -1,
            groups_ptr && device.is_ok() ? static_cast<unsigned long long>(device.value()) : 0,
            groups_ptr && subset.is_ok() ? static_cast<long long>(subset.value()) : -1);
    };
    const GuestAddr physical_device = physical_device_for_instance(m.arg_ptr(0));
    if (physical_device == 0) {
        report(VK_ERROR_INITIALIZATION_FAILED, 0, false, false, false, false, false);
        m.set_return(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED));
        return;
    }
    if (count_ptr == 0) {
        report(VK_ERROR_OUT_OF_HOST_MEMORY, 0, false, false, false, false, false);
        m.set_return(static_cast<u64>(
            static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    if (groups_ptr == 0) {
        const bool count_written = m.write_u32(count_ptr, 1).is_ok();
        report(VK_SUCCESS, 0, false, count_written, false, false, false);
        m.set_return(VK_SUCCESS);
        return;
    }
    const auto capacity = m.memory().read_u32(count_ptr);
    if (capacity.is_err() || capacity.value() == 0) {
        const bool count_written = m.write_u32(count_ptr, 0).is_ok();
        report(VK_INCOMPLETE, 0, capacity.is_ok(), count_written, false, false, false);
        m.set_return(VK_INCOMPLETE);
        return;
    }

    const bool group_count_written = m.write_u32(groups_ptr + count_offset, 1).is_ok();
    const bool device_written =
        m.write_ptr(groups_ptr + devices_offset, physical_device).is_ok();
    const bool subset_written = m.write_u32(groups_ptr + subset_offset, 0).is_ok();
    const bool count_written = m.write_u32(count_ptr, 1).is_ok();
    report(VK_SUCCESS, capacity.value(), true, count_written,
           group_count_written, device_written, subset_written);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkGetPhysicalDeviceExternalBufferProperties(
    Marshaler& m) {
    const GuestAddr props = m.arg_ptr(2);
    if (props == 0) return;
    const GuestAddr payload = props + (m.cpu_is_64bit() ? 16 : 8);
    std::vector<u8> zeroed(12, 0);
    (void)m.memory().write_bytes(payload, zeroed.data(), zeroed.size());
}

void VulkanManager::impl_vkGetPhysicalDeviceExternalFenceProperties(
    Marshaler& m) {
    impl_vkGetPhysicalDeviceExternalBufferProperties(m);
}

void VulkanManager::impl_vkGetPhysicalDeviceExternalSemaphoreProperties(
    Marshaler& m) {
    impl_vkGetPhysicalDeviceExternalBufferProperties(m);
}

void VulkanManager::impl_vkGetPhysicalDeviceFeatures2(Marshaler& m) {
    namespace layout = vulkan_instance_layout;
    const GuestAddr props = m.arg_ptr(1);
    if (!props || !owns_physical_device(m.arg_ptr(0))) return;
    const bool wide = m.cpu_is_64bit();
    write_physical_device_features(m, props + layout::PhysicalDeviceFeatures2_features(wide));
    auto next = m.read_ptr(props + layout::PhysicalDeviceFeatures2_pNext(wide));
    for (unsigned i = 0; next && next.value() && i < 128; ++i) {
        const auto node = next.value();
        const auto type = m.memory().read_u32(node + layout::BaseOutStructure_sType(wide));
        if (!type) return;
        // Structures this device does not know are left untouched.
        if (const auto* entry = vulkan_features::find(type.value())) write_feature_struct(m, node, *entry);
        next = m.read_ptr(node + layout::BaseOutStructure_pNext(wide));
    }
}

void VulkanManager::impl_vkGetPhysicalDeviceFormatProperties2(Marshaler& m) {
    const GuestAddr props = m.arg_ptr(2);
    if (!props || !owns_physical_device(m.arg_ptr(0))) return;
    const GuestAddr payload = props + vulkan_instance_layout::FormatProperties2_formatProperties(m.cpu_is_64bit());
    write_format_properties(m, m.arg32(1), payload);
}

void VulkanManager::impl_vkGetPhysicalDeviceImageFormatProperties2(
    Marshaler& m) {
    namespace layout = vulkan_instance_layout;
    const auto info = m.arg_ptr(1);
    const auto props = m.arg_ptr(2);
    m.set_return(layout::validation_failed);
    if (!info || !props || !owns_physical_device(m.arg_ptr(0))) return;
    const bool wide = m.cpu_is_64bit();
    const auto type = m.memory().read_u32(info + layout::PhysicalDeviceImageFormatInfo2_sType(wide));
    const auto format = m.memory().read_u32(info + layout::PhysicalDeviceImageFormatInfo2_format(wide));
    const auto image_type = m.memory().read_u32(info + layout::PhysicalDeviceImageFormatInfo2_type(wide));
    const auto tiling = m.memory().read_u32(info + layout::PhysicalDeviceImageFormatInfo2_tiling(wide));
    const auto usage = m.memory().read_u32(info + layout::PhysicalDeviceImageFormatInfo2_usage(wide));
    const auto flags = m.memory().read_u32(info + layout::PhysicalDeviceImageFormatInfo2_flags(wide));
    auto input = m.read_ptr(info + layout::PhysicalDeviceImageFormatInfo2_pNext(wide));
    if (!type || !format || !image_type || !tiling || !usage || !flags || !input ||
        type.value() != layout::ImageFormatInfo2_type) return;

    u32 stencil_usage = 0;
    for (unsigned i = 0; input && input.value() && i < 128; ++i) {
        const auto node = input.value();
        const auto kind = m.memory().read_u32(node + layout::BaseOutStructure_sType(wide));
        if (!kind) return;
        if (kind.value() == layout::ExternalImageFormatInfo_type) {
            const auto handle = m.memory().read_u32(node + layout::PhysicalDeviceExternalImageFormatInfo_handleType(wide));
            if (!handle) return;
            if (handle.value()) {
                m.set_return(static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED));
                return;
            }
        } else if (kind.value() == layout::ImageStencilUsageCreateInfo_type) {
            // Core 1.2: the stencil aspect's usage. The answer covers usage and
            // stencilUsage together (refpage VkImageStencilUsageCreateInfo).
            const auto stencil = m.memory().read_u32(node + layout::ImageStencilUsageCreateInfo_stencilUsage(wide));
            if (!stencil || !stencil.value()) return;
            stencil_usage = stencil.value();
        }
        input = m.read_ptr(node + layout::BaseOutStructure_pNext(wide));
    }
    if (!input || input.value()) return;
    auto output = m.read_ptr(props + layout::BaseOutStructure_pNext(wide));
    for (unsigned i = 0; output && output.value() && i < 128; ++i) {
        const auto node = output.value();
        const auto kind = m.memory().read_u32(node + layout::BaseOutStructure_sType(wide));
        if (!kind) return;
        if (kind.value() == layout::ExternalImageFormatProperties_type) {
            const auto external = node + layout::ExternalImageFormatProperties_externalMemoryProperties(wide);
            (void)m.write_u32(external + layout::ExternalMemoryProperties_externalMemoryFeatures(wide), 0);
            (void)m.write_u32(external + layout::ExternalMemoryProperties_exportFromImportedHandleTypes(wide), 0);
            (void)m.write_u32(external + layout::ExternalMemoryProperties_compatibleHandleTypes(wide), 0);
        } else if (kind.value() == layout::SamplerYcbcrConversionImageFormatProperties_type) {
            // Core 1.1: no multi-planar format is offered, so one descriptor.
            (void)m.write_u32(node + layout::SamplerYcbcrConversionImageFormatProperties_combinedImageSamplerDescriptorCount(wide), 1);
        }
        output = m.read_ptr(node + layout::BaseOutStructure_pNext(wide));
    }
    if (!output || output.value()) return;
    m.set_return(write_image_format_properties(m, props + layout::ImageFormatProperties2_imageFormatProperties(wide),
                                              format.value(), image_type.value(), tiling.value(),
                                              usage.value() | stencil_usage, flags.value()));
}

void VulkanManager::impl_vkGetPhysicalDeviceMemoryProperties2(Marshaler& m) {
    const GuestAddr props = m.arg_ptr(1);
    if (props == 0) return;
    write_physical_device_memory_properties(
        m, props + vulkan_instance_layout::PhysicalDeviceMemoryProperties2_memoryProperties(m.cpu_is_64bit()));
}

void VulkanManager::impl_vkGetPhysicalDeviceProperties2(Marshaler& m) {
    namespace layout = vulkan_instance_layout;
    const GuestAddr props = m.arg_ptr(1);
    if (props == 0) return;
    const bool wide = m.cpu_is_64bit();
    write_physical_device_properties(m, props + layout::PhysicalDeviceProperties2_properties(wide));
    // Output structures this device does not know are left untouched.
    auto next = m.read_ptr(props + layout::BaseOutStructure_pNext(wide));
    for (unsigned i = 0; next && next.value() && i < 128; ++i) {
        const auto node = next.value();
        const auto type = m.memory().read_u32(node + layout::BaseOutStructure_sType(wide));
        if (!type) return;
        const u32 samples = m.memory()
                                .read_u32(props + layout::PhysicalDeviceProperties2_properties(wide) +
                                          layout::PhysicalDeviceProperties_limits(wide) +
                                          layout::PhysicalDeviceLimits_framebufferColorSampleCounts(wide))
                                .value_or(1);
        (void)write_property_struct(m, node, type.value(), samples);
        next = m.read_ptr(node + layout::BaseOutStructure_pNext(wide));
    }
}

void VulkanManager::impl_vkGetPhysicalDeviceQueueFamilyProperties2(
    Marshaler& m) {
    const GuestAddr count_ptr = m.arg_ptr(1);
    const GuestAddr props_ptr = m.arg_ptr(2);
    if (count_ptr == 0) return;
    if (props_ptr == 0) {
        (void)m.write_u32(count_ptr, 1);
        return;
    }
    const auto capacity = m.memory().read_u32(count_ptr);
    if (capacity.is_err() || capacity.value() == 0) {
        (void)m.write_u32(count_ptr, 0);
        return;
    }
    write_queue_family_properties(
        m, props_ptr + vulkan_instance_layout::QueueFamilyProperties2_queueFamilyProperties(m.cpu_is_64bit()));
    (void)m.write_u32(count_ptr, 1);
}

void VulkanManager::impl_vkGetPhysicalDeviceSparseImageFormatProperties2(
    Marshaler& m) {
    const GuestAddr count_ptr = m.arg_ptr(2);
    if (count_ptr != 0) (void)m.write_u32(count_ptr, 0);
}


// =============================================================================
// Device memory and buffers
// =============================================================================

void VulkanManager::impl_vkAllocateMemory(Marshaler& m) {
    std::shared_lock checking(m_queue_mutex);
    // VkResult vkAllocateMemory(VkDevice, const VkMemoryAllocateInfo*,
    //                           const VkAllocationCallbacks*, VkDeviceMemory*)
    const u64 device = static_cast<u64>(m.arg_ptr(0));
    const GuestAddr info = m.arg_ptr(1);
    const GuestAddr out_memory = m.arg_ptr(3);
    if (out_memory == 0 || info == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    (void)m.write_u64(out_memory, 0);
    if (!m_devices.contains(device)) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }

    namespace layout = vulkan_instance_layout;
    const bool wide = m.cpu_is_64bit();
    const auto type = m.memory().read_u32(info + layout::MemoryAllocateInfo_sType(wide));
    const auto chain = m.read_ptr(info + layout::MemoryAllocateInfo_pNext(wide));
    const auto size_result = m.memory().read_u64(info + layout::MemoryAllocateInfo_allocationSize(wide));
    const auto type_index = m.memory().read_u32(info + layout::MemoryAllocateInfo_memoryTypeIndex(wide));
    const auto diagnose = [&](const char* reason, u32 structure_type = 0,
                              u64 first = 0, u64 second = 0) {
        if (!log_refusal()) return;
        char chain_buf[160];
        usize chain_len = 0;
        chain_buf[0] = '\0';
        if (chain) {
            GuestAddr node = chain.value();
            for (u32 i = 0; node && i < 8; ++i) {
                const auto kind = m.memory().read_u32(node + layout::BaseOutStructure_sType(wide));
                const auto tail = m.read_ptr(node + layout::BaseOutStructure_pNext(wide));
                if (!kind || !tail) break;
                const int wrote = std::snprintf(
                    chain_buf + chain_len, sizeof(chain_buf) - chain_len, "%s%u",
                    chain_len ? "," : "", kind.value());
                if (wrote < 0 || static_cast<usize>(wrote) >= sizeof(chain_buf) - chain_len) break;
                chain_len += static_cast<usize>(wrote);
                node = tail.value();
            }
        }
        std::array<u8, 32> raw{};
        (void)m.memory().read_bytes(info, raw.data(), raw.size());
        std::fprintf(stderr,
                     "[vulkan] vkAllocateMemory refused: %s sType=%u size=%llu memoryType=%u "
                     "pNextType=%u detail=0x%llx,0x%llx bda=%u chain=[%s] info=0x%llx "
                     "raw=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x"
                     "%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\n",
                     reason, type.value_or(0), static_cast<unsigned long long>(size_result.value_or(0)),
                     type_index.value_or(~u32{0}), structure_type,
                     static_cast<unsigned long long>(first), static_cast<unsigned long long>(second),
                     m_devices.at(device).buffer_device_address ? 1u : 0u, chain_buf,
                     static_cast<unsigned long long>(info),
                     raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
                     raw[8], raw[9], raw[10], raw[11], raw[12], raw[13], raw[14], raw[15],
                     raw[16], raw[17], raw[18], raw[19], raw[20], raw[21], raw[22], raw[23],
                     raw[24], raw[25], raw[26], raw[27], raw[28], raw[29], raw[30], raw[31]);
    };
    if (!type || !chain || !size_result || !type_index ||
        type.value() != layout::MemoryAllocateInfo_type || !size_result.value() ||
        (type_index.value() != kPrivateMemoryType && type_index.value() != kHostMemoryType)) {
        diagnose("invalid allocation info");
        m.set_return(layout::validation_failed);
        return;
    }
    MemoryAllocation allocation;
    const u64 size = size_result.value();
    const bool device_address_feature = m_devices.at(device).buffer_device_address;
    // VUID-VkMemoryAllocateInfo-pNext-pNext: the core 1.1/1.2 structures are
    // processed; the others (VkMemoryPriorityAllocateInfoEXT, NV dedicated
    // allocation, import structures, ...) belong to extensions this device
    // does not expose and are skipped (spec "Valid Usage for Structure
    // Pointer Chains"). pAllocator is accepted and not called.
    u32 result = layout::validation_failed;
    u64 capture_address = 0;
    u32 last_structure = 0;
    u64 detail_first = 0;
    u64 detail_second = 0;
    const char* chain_reason = "invalid allocation chain";
    const bool walked = vulkan_chain::walk(m, chain.value(), [&](u32 kind, GuestAddr node) {
        last_structure = kind;
        detail_first = detail_second = 0;
        if (kind == layout::DedicatedAllocateInfo_type) {
            const auto image_handle = m.memory().read_u64(node + layout::MemoryDedicatedAllocateInfo_image(wide));
            const auto buffer_handle = m.memory().read_u64(node + layout::MemoryDedicatedAllocateInfo_buffer(wide));
            detail_first = image_handle.value_or(0);
            detail_second = buffer_handle.value_or(0);
            if (!image_handle || !buffer_handle || (image_handle.value() && buffer_handle.value())) {
                chain_reason = "dedicated both-or-unreadable";
                return false;
            }
            if (image_handle.value()) {
                const auto image = m_images.find(image_handle.value());
                if (image == m_images.end() || image->second.device != device) {
                    chain_reason = "dedicated unknown image";
                    return false;
                }
                if (image->second.swapchain) {
                    chain_reason = "dedicated swapchain image";
                    return false;
                }
                if (size < image->second.memory_size) {
                    chain_reason = "dedicated image size";
                    detail_second = image->second.memory_size;
                    return false;
                }
                allocation.dedicated_image = image_handle.value();
            } else if (buffer_handle.value()) {
                const auto buffer = m_buffers.find(buffer_handle.value());
                if (buffer == m_buffers.end() || buffer->second.device != device) {
                    chain_reason = "dedicated unknown buffer";
                    return false;
                }
                if (size < buffer->second.size) {
                    chain_reason = "dedicated buffer size";
                    detail_second = buffer->second.size;
                    return false;
                }
                allocation.dedicated_buffer = buffer_handle.value();
            }
        } else if (kind == layout::MemoryAllocateFlagsInfo_type) {
            // Core 1.1/1.2 VkMemoryAllocateFlagsInfo. One physical device:
            // deviceMask must be 1 (VUID-VkMemoryAllocateFlagsInfo-deviceMask-
            // 00675/00676). DEVICE_ADDRESS needs bufferDeviceAddress (VUID-
            // VkMemoryAllocateInfo-flags-03331); CAPTURE_REPLAY needs
            // bufferDeviceAddressCaptureReplay, which is not offered (-03330).
            const auto flags = m.memory().read_u32(node + layout::MemoryAllocateFlagsInfo_flags(wide));
            const auto mask = m.memory().read_u32(node + layout::MemoryAllocateFlagsInfo_deviceMask(wide));
            detail_first = flags.value_or(0);
            detail_second = mask.value_or(0);
            if (!flags || !mask) {
                chain_reason = "flags unreadable";
                return false;
            }
            const u32 bits = flags.value();
            if (bits & ~(layout::memory_allocate_device_mask | layout::memory_allocate_device_address)) {
                chain_reason = "flags unsupported bits";
                return false;
            }
            if ((bits & layout::memory_allocate_device_mask) && mask.value() != 1) {
                chain_reason = "flags deviceMask";
                return false;
            }
            if ((bits & layout::memory_allocate_device_address) && !device_address_feature) {
                chain_reason = "flags DEVICE_ADDRESS without feature";
                return false;
            }
            allocation.allocate_flags = bits;
        } else if (kind == layout::MemoryOpaqueCaptureAddressAllocateInfo_type) {
            // VUID-VkMemoryAllocateInfo-opaqueCaptureAddress-03329: nonzero
            // only with CAPTURE_REPLAY, which -03330 rules out here.
            const auto address = m.memory().read_u64(
                node + layout::MemoryOpaqueCaptureAddressAllocateInfo_opaqueCaptureAddress(wide));
            if (!address) {
                chain_reason = "opaque capture unreadable";
                return false;
            }
            capture_address = address.value();
        } else if (kind == layout::ExportMemoryAllocateInfo_type) {
            // No external memory handle type is exportable (every
            // VkExternalMemoryProperties this device reports is empty).
            const auto handles = m.memory().read_u32(node + layout::ExportMemoryAllocateInfo_handleTypes(wide));
            if (!handles) {
                chain_reason = "export handles unreadable";
                return false;
            }
            detail_first = handles.value();
            if (handles.value()) {
                result = layout::invalid_external_handle;
                chain_reason = "export handle types";
                return false;
            }
        }
        return true;
    });
    if (!walked || capture_address) {
        if (walked) diagnose("opaque capture address", layout::MemoryOpaqueCaptureAddressAllocateInfo_type,
                             capture_address);
        else diagnose(chain_reason, last_structure, detail_first, detail_second);
        m.set_return(result);
        return;
    }

    const auto max_size = m_backend->max_buffer_length();
    if ((max_size && size > max_size) || size > std::numeric_limits<usize>::max() / 2) {
        m.set_return(vulkan_instance_layout::out_of_device_memory);
        return;
    }
    allocation.size = size;
    allocation.device = device;
    allocation.type = type_index.value();
    ::vitreo::graphics::BackendHeapDesc desc{};
    desc.size = size;
    // Type 0 is the GPU-private placement heap optimal images are placed in;
    // type 1 is the CPU-visible heap the guest maps, a shared placement heap
    // (optimal images may bind to it) when the backend has them. Whole 64 KiB
    // granules, so vkMapMemory's whole-page remap stays inside the heap.
    desc.cpu_visible = allocation.type == kHostMemoryType;
    // Barriers, pass dependencies and semaphore waits order every access.
    desc.stage_ordering = true;
    // Descriptor sets hold addresses into it that no draw declares.
    desc.always_resident = true;
    desc.buffers_only = allocation.type == kHostMemoryType && !m_backend->supports_placement_heaps();
    if (desc.cpu_visible && !desc.buffers_only) {
        constexpr u64 kGranule = 64u * 1024u;
        desc.size = (size + kGranule - 1u) / kGranule * kGranule;
    }
    // Mapping and wiring its pages takes the kernel a while: a program that
    // streams textures in must not stop the threads recording the frame.
    checking.unlock();
    allocation.heap = m_backend->create_heap(desc);
    if (!allocation.heap || !allocation.heap->buffer() ||
        (allocation.type == kHostMemoryType && !allocation.heap->host_pointer())) {
        m.set_return(vulkan_instance_layout::out_of_device_memory);
        return;
    }

    allocation.heap_buffer = std::make_shared<HeapBuffer>(HeapBuffer{allocation.heap->buffer()});

    const u64 handle = allocate_handle();
    {
        std::lock_guard lock(m_queue_mutex);
        if (!m_devices.contains(device)) {  // destroyed meanwhile
            m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
            return;
        }
        m_allocations.emplace(handle, std::move(allocation));
    }
    (void)m.write_u64(out_memory, handle);
    VITREO_TRACE("[vulkan] vkAllocateMemory size=%llu -> 0x%llx\n",
                 static_cast<unsigned long long>(size),
                 static_cast<unsigned long long>(handle));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkFreeMemory(Marshaler& m) {
    // The images placed in the memory were destroyed first: they keep its heap.
    Graveyard dead;
    decltype(m_allocations)::node_type freed;
    {
        std::lock_guard lock(m_queue_mutex);
        settle_objects(dead);
        usize index = 1;  // skip device
        freed = m_allocations.extract(read_handle64(m, index));
        if (freed) close_bound_buffers(freed.mapped());
        if (freed && freed.mapped().heap_buffer) freed.mapped().heap_buffer->buffer = nullptr;
        ++m_object_epoch;
    }
    // vkFreeMemory implicitly unmaps the guest range before releasing storage.
    // Both are calls into the kernel, which the recording threads do not wait
    // for.
    if (freed && freed.mapped().mapped_addr != 0) {
        (void)m.memory().unmap_region(freed.mapped().mapped_addr, freed.mapped().mapped_size);
    }
}

void VulkanManager::impl_vkMapMemory(Marshaler& m) {
    // Shared: it changes this allocation only, whose use the application
    // synchronizes (vkMapMemory, "Host Synchronization").
    std::shared_lock lock(m_queue_mutex);
    // VkResult vkMapMemory(VkDevice, VkDeviceMemory, VkDeviceSize offset,
    //                      VkDeviceSize size, VkMemoryMapFlags, void** ppData)
    // Three 64-bit values in the middle, so on x86 every later argument sits
    // two slots further along than its parameter position.
    usize index = 1;
    const u64 memory_handle = read_handle64(m, index);
    const u64 offset = read_handle64(m, index);
    const u64 size = read_handle64(m, index);
    const u32 flags = m.arg32(index++);
    const GuestAddr out_data = static_cast<GuestAddr>(m.arg(index));
    if (out_data == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    (void)m.write_ptr(out_data, 0);
    if (flags) {
        m.set_return(vulkan_instance_layout::validation_failed);
        return;
    }


    auto it = m_allocations.find(memory_handle);
    if (it == m_allocations.end() || it->second.heap == nullptr) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }
    if (it->second.type != kHostMemoryType) {
        // VUID-vkMapMemory-memory-00682: only HOST_VISIBLE memory maps.
        m.set_return(vulkan_instance_layout::memory_map_failed);
        return;
    }
    if (it->second.mapped_addr != 0) {
        // Vulkan forbids mapping an allocation that is already mapped.
        VITREO_TRACE("[vulkan] vkMapMemory on an already-mapped allocation\n");
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }
    if (offset > it->second.size) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }

    // VK_WHOLE_SIZE maps from the offset to the end of the allocation.
    constexpr u64 VK_WHOLE_SIZE = ~0ULL;
    u64 map_size = (size == VK_WHOLE_SIZE) ? (it->second.size - offset) : size;
    if (map_size == 0 || map_size > it->second.size - offset) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }

    auto* host = static_cast<u8*>(it->second.heap->host_pointer());
    if (host == nullptr) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }

    // Remap whole host pages so subpage VkDeviceSize offsets preserve the
    // physical backing and the required address-minus-offset alignment.
    const auto host_page = static_cast<usize>(getpagesize());
    const usize alignment = std::max<usize>(host_page, GUEST_PAGE_SIZE);
    const usize subpage = static_cast<usize>(offset % alignment);
    const usize aligned = align_up(static_cast<usize>(map_size) + subpage, alignment);
    GuestAddr base = 0;
    for (int attempt = 0; attempt < 8 && base == 0; ++attempt) {
        GuestAddr candidate = m.memory().find_free_gap(m_next_map_hint.load(std::memory_order_relaxed), aligned, alignment);
        if (candidate == 0) candidate = m.memory().find_free_gap(0x10000000, aligned, alignment);
        if (candidate == 0) break;
        auto result = m.memory().map_region_backed(candidate, aligned, host + (offset - subpage),
                                                   MemoryProtection::ReadWrite);
        if (result.is_ok()) {
            base = candidate;
        } else {
            // Another thread took the gap between scan and bind; move past it.
            m_next_map_hint.store(candidate + static_cast<GuestAddr>(aligned), std::memory_order_relaxed);
        }
    }
    if (!base) {
        m.set_return(vulkan_instance_layout::memory_map_failed);
        return;
    }
    const auto mapped = base + subpage;
    if (m.write_ptr(out_data, mapped).is_err()) {
        (void)m.memory().unmap_region(base, aligned);
        m.set_return(vulkan_instance_layout::validation_failed);
        return;
    }
    it->second.mapped_addr = base;
    it->second.mapped_size = aligned;
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkUnmapMemory(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex);  // as vkMapMemory
    usize index = 1;
    const u64 memory_handle = read_handle64(m, index);
    auto it = m_allocations.find(memory_handle);
    if (it == m_allocations.end() || it->second.mapped_addr == 0) return;

    (void)m.memory().unmap_region(it->second.mapped_addr, it->second.mapped_size);
    it->second.mapped_addr = 0;
    it->second.mapped_size = 0;
}

void VulkanManager::impl_vkFlushMappedMemoryRanges(Marshaler& m) {
    // The advertised memory type is HOST_COHERENT, which means writes are
    // visible to the device without an explicit flush - and on unified memory
    // that is genuinely true rather than a simplification. Succeeding here is
    // correct, not a stub.
    (void)m.arg(0);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkInvalidateMappedMemoryRanges(Marshaler& m) {
    (void)m.arg(0);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkCreateBuffer(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex);
    // VkResult vkCreateBuffer(VkDevice, const VkBufferCreateInfo*,
    //                         const VkAllocationCallbacks*, VkBuffer*)
    const u64 device = static_cast<u64>(m.arg_ptr(0));
    const GuestAddr info = m.arg_ptr(1);
    const GuestAddr out_buffer = m.arg_ptr(3);
    if (out_buffer == 0 || info == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    (void)m.write_u64(out_buffer, 0);
    if (!m_devices.contains(device)) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }

    // VkBufferCreateInfo { sType, pNext, flags, VkDeviceSize size,
    //                      VkBufferUsageFlags usage, ... }
    // size is 64-bit and 8-aligned: +16 on 32-bit (sType 0, pNext 4, flags 8,
    // pad 12), +24 on 64-bit.
    const u32 size_offset = m.cpu_is_64bit() ? 24u : 16u;
    const auto size_result = m.memory().read_u64(info + size_offset);
    const auto usage_result = m.memory().read_u32(info + size_offset + 8);
    if (size_result.is_err() || size_result.value() == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }

    BufferState buffer;
    buffer.device = device;
    buffer.size = size_result.value();
    buffer.usage = usage_result.is_ok() ? usage_result.value() : 0;

    buffer.record = {m_shader_resources, device};
    const u64 handle = buffer.record.handle();
    if (handle == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    m_buffers.add(handle, std::move(buffer));
    (void)m.write_u64(out_buffer, handle);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyBuffer(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex);
    usize index = 1;
    const u64 buffer = read_handle64(m, index);
    if (m_buffers.find(buffer) != m_buffers.end()) m_buffers.bury(buffer);
}

void VulkanManager::impl_vkGetBufferMemoryRequirements(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex);
    // void vkGetBufferMemoryRequirements(VkDevice, VkBuffer,
    //                                    VkMemoryRequirements*)
    // VkMemoryRequirements { VkDeviceSize size; VkDeviceSize alignment;
    //                        uint32_t memoryTypeBits; }
    usize index = 1;
    const u64 buffer = read_handle64(m, index);
    const GuestAddr out_requirements = static_cast<GuestAddr>(m.arg(index));
    if (out_requirements == 0) return;

    auto it = m_buffers.find(buffer);
    const u64 size = it != m_buffers.end() ? it->second.size : 0;
    write_memory_requirements(m, out_requirements, size);
}

void VulkanManager::impl_vkBindBufferMemory(Marshaler& m) {
    // Shared: it changes only the buffer, which the application synchronizes.
    std::shared_lock lock(m_queue_mutex);
    // VkResult vkBindBufferMemory(VkDevice, VkBuffer, VkDeviceMemory,
    //                             VkDeviceSize memoryOffset)
    usize index = 1;
    const u64 buffer = read_handle64(m, index);
    const u64 memory_handle = read_handle64(m, index);
    const u64 offset = read_handle64(m, index);

    m.set_return(bind_buffer_memory(m.arg_ptr(0), buffer, memory_handle, offset));
}

u32 VulkanManager::bind_buffer_memory(u64 device, u64 buffer, u64 memory_handle, u64 offset) {
    namespace layout = vulkan_instance_layout;
    auto buffer_it = m_buffers.find(buffer);
    auto memory_it = m_allocations.find(memory_handle);
    if (buffer_it == m_buffers.end() || memory_it == m_allocations.end() ||
        buffer_it->second.device != device || memory_it->second.device != device) {
        return layout::validation_failed;
    }
    if (memory_it->second.dedicated_image || (memory_it->second.dedicated_buffer &&
        (memory_it->second.dedicated_buffer != buffer || offset))) return layout::validation_failed;
    // VUID-vkBindBufferMemory-bufferDeviceAddress-03339: a SHADER_DEVICE_ADDRESS
    // buffer binds only to memory allocated with DEVICE_ADDRESS (whose Metal
    // heap buffer has a GPU address vkGetBufferDeviceAddress reports).
    if (const auto owner = m_devices.find(device); owner != m_devices.end() && owner->second.buffer_device_address &&
        (buffer_it->second.usage & layout::buffer_device_address_usage) &&
        !(memory_it->second.allocate_flags & layout::memory_allocate_device_address)) {
        return layout::validation_failed;
    }
    // Binding twice is a use error in Vulkan, and silently rebinding would
    // leave earlier descriptors pointing at the previous allocation.
    if (buffer_it->second.bound) {
        VITREO_TRACE("[vulkan] vkBindBufferMemory on an already-bound buffer\n");
        return layout::validation_failed;
    }
    if (offset % 256 || offset > memory_it->second.size ||
        buffer_it->second.size > memory_it->second.size - offset) {
        return layout::validation_failed;
    }

    buffer_it->second.bound_memory = memory_handle;
    buffer_it->second.bound_offset = offset;
    buffer_it->second.bound = true;
    buffer_it->second.heap = memory_it->second.heap_buffer;
    if (auto* heap = memory_it->second.heap ? memory_it->second.heap->buffer() : nullptr;
        heap && heap->device_address()) {
        buffer_it->second.address = heap->device_address() + offset;
        describe_buffer(buffer_it->second);
        note_bound_buffer(memory_it->second, buffer_it->second);
    }
    return VK_SUCCESS;
}

// =============================================================================
// Images and image views
// =============================================================================

namespace vf = vulkan_formats;




void VulkanManager::impl_vkDestroyImage(Marshaler& m) {
    // Shared: every recording thread needs the lock, and a streaming program
    // destroys images all the time. settle_objects takes the image and the
    // views that outlive it out of their tables.
    std::shared_lock lock(m_queue_mutex);
    usize index = 1;
    const u64 image = read_handle64(m, index);
    const auto owned = m_images.find(image);
    if (owned == m_images.end() || owned->second.swapchain ||
        owned->second.device != m.arg_ptr(0)) return;
    m_images.bury(image);
}

template <typename Table>
usize VulkanManager::settled_size(Table& table) {
    Graveyard dead;
    std::lock_guard lock(m_queue_mutex);
    settle_objects(dead);
    return table.size();
}
usize VulkanManager::buffer_count() { return settled_size(m_buffers); }
usize VulkanManager::image_count() { return settled_size(m_images); }
usize VulkanManager::image_view_count() { return settled_size(m_image_views); }

void VulkanManager::settle_objects(Graveyard& dead) {
    m_buffers.settle();
    m_buffer_views.settle();
    m_images.settle();
    m_image_views.settle();
    const auto take = [this](auto& table, u64 handle, auto& into) {
        auto node = table.extract(handle);
        if (!node) return;
        // It lives on for a while, but no descriptor update may find it.
        if constexpr (requires { node.mapped().record; }) node.mapped().record.close();
        into.push_back(std::move(node));
        ++m_object_epoch;
    };
    for (const u64 view : m_image_views.take_buried()) {
        const auto it = m_image_views.find(view);
        if (it == m_image_views.end()) continue;
        if (const auto image = m_images.find(it->second.image); image != m_images.end()) {
            std::erase(image->second.views, view);
        }
        take(m_image_views, view, dead.image_views);
    }
    for (const u64 image : m_images.take_buried()) {
        const auto it = m_images.find(image);
        if (it == m_images.end()) continue;
        // Views outliving their image would reference a destroyed texture.
        for (const u64 view : it->second.views) take(m_image_views, view, dead.image_views);
        take(m_images, image, dead.images);
    }
    for (const u64 view : m_buffer_views.take_buried()) take(m_buffer_views, view, dead.buffer_views);
    for (const u64 buffer : m_buffers.take_buried()) take(m_buffers, buffer, dead.buffers);
}


void VulkanManager::write_memory_requirements(Marshaler& m, GuestAddr output, u64 size, u64 alignment,
                                              u32 type_bits) {
    namespace layout = vulkan_instance_layout;
    const bool wide = m.cpu_is_64bit();
    (void)m.write_u64(output + layout::MemoryRequirements_size(wide), size);
    (void)m.write_u64(output + layout::MemoryRequirements_alignment(wide), alignment);
    (void)m.write_u32(output + layout::MemoryRequirements_memoryTypeBits(wide), type_bits);
}

void VulkanManager::get_memory_requirements2(Marshaler& m, bool image) {
    namespace layout = vulkan_instance_layout;
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(2);
    if (!info || !output) return;
    const bool wide = m.cpu_is_64bit();
    const auto type = m.memory().read_u32(info);
    const auto output_type = m.memory().read_u32(output + layout::MemoryRequirements2_sType(wide));
    const auto handle = m.memory().read_u64(info + (image ?
        layout::ImageMemoryRequirementsInfo2_image(wide) :
        layout::BufferMemoryRequirementsInfo2_buffer(wide)));
    if (!type || !output_type || !handle || output_type.value() != layout::MemoryRequirements2_type ||
        type.value() != (image ? layout::ImageRequirementsInfo2_type : layout::BufferRequirementsInfo2_type)) return;
    std::shared_lock lock(m_queue_mutex);
    u64 size, alignment = 256;
    u32 type_bits = (1u << kPrivateMemoryType) | (1u << kHostMemoryType);
    if (image) {
        const auto it = m_images.find(handle.value());
        if (it == m_images.end() || it->second.device != m.arg_ptr(0) || it->second.swapchain) return;
        const auto& state = it->second;
        size = state.memory_size;
        alignment = state.memory_alignment;
        type_bits = state.memory_type_bits;
    } else {
        const auto it = m_buffers.find(handle.value());
        if (it == m_buffers.end() || it->second.device != m.arg_ptr(0)) return;
        size = it->second.size;
    }
    write_memory_requirements(m, output + layout::MemoryRequirements2_memoryRequirements(wide), size, alignment,
                              type_bits);

    auto next = m.read_ptr(output + layout::MemoryRequirements2_pNext(wide));
    for (unsigned i = 0; next && next.value() && i < 128; ++i) {
        const auto node = next.value();
        const auto node_type = m.memory().read_u32(node + layout::BaseOutStructure_sType(wide));
        if (!node_type) break;
        if (node_type.value() == layout::DedicatedRequirements_type) {
            (void)m.write_u32(node + layout::MemoryDedicatedRequirements_prefersDedicatedAllocation(wide), 0);
            (void)m.write_u32(node + layout::MemoryDedicatedRequirements_requiresDedicatedAllocation(wide), 0);
        }
        next = m.read_ptr(node + layout::BaseOutStructure_pNext(wide));
    }
}

void VulkanManager::impl_vkGetBufferMemoryRequirements2(Marshaler& m) {
    get_memory_requirements2(m, false);
}
void VulkanManager::impl_vkGetImageMemoryRequirements2(Marshaler& m) {
    get_memory_requirements2(m, true);
}
void VulkanManager::impl_vkGetImageSparseMemoryRequirements2(Marshaler& m) {
    namespace layout = vulkan_instance_layout;
    const auto info = m.arg_ptr(1);
    const auto count = m.arg_ptr(2);
    if (!info || !count) return;
    const bool wide = m.cpu_is_64bit();
    const auto type = m.memory().read_u32(info + layout::ImageSparseMemoryRequirementsInfo2_sType(wide));
    const auto handle = m.memory().read_u64(info + layout::ImageSparseMemoryRequirementsInfo2_image(wide));
    if (!type || type.value() != layout::SparseRequirementsInfo2_type || !handle) return;
    write_sparse_image_requirement_count(m, handle.value(), count);
}

void VulkanManager::impl_vkGetImageSparseMemoryRequirements(Marshaler& m) {
    usize index = 1;
    const auto image = read_handle64(m, index);
    write_sparse_image_requirement_count(m, image, m.arg_ptr(index));
}

void VulkanManager::write_sparse_image_requirement_count(Marshaler& m, u64 image, GuestAddr count) {
    if (!count) return;
    std::lock_guard lock(m_queue_mutex);
    const auto it = m_images.find(image);
    if (it != m_images.end() && it->second.device == m.arg_ptr(0)) (void)m.write_u32(count, 0);
}

void VulkanManager::impl_vkBindImageMemory(Marshaler& m) {
    // Shared: it changes only the image, which the application synchronizes.
    std::shared_lock lock(m_queue_mutex);
    // VkResult vkBindImageMemory(VkDevice, VkImage, VkDeviceMemory,
    //                            VkDeviceSize memoryOffset)
    usize index = 1;
    const u64 image = read_handle64(m, index);
    const u64 memory_handle = read_handle64(m, index);
    const u64 offset = read_handle64(m, index);

    m.set_return(bind_image_memory(m.arg_ptr(0), image, memory_handle, offset));
}


void VulkanManager::bind_memory2(Marshaler& m, bool image) {
    namespace layout = vulkan_instance_layout;
    const auto device = m.arg_ptr(0);
    const auto count = m.arg32(1);
    const auto infos = m.arg_ptr(2);
    const bool wide = m.cpu_is_64bit();
    m.set_return(layout::validation_failed);
    if (!count || !infos) return;
    const auto stride = image ? layout::BindImageMemoryInfo_size(wide) : layout::BindBufferMemoryInfo_size(wide);
    // As vkBindBufferMemory and vkBindImageMemory, except that binding an
    // image to a swapchain's (a chained structure) changes that image too.
    bool chained = false;
    for (u32 i = 0; image && i < count; ++i) {
        const auto chain = m.read_ptr(infos + u64{i} * stride + layout::BindImageMemoryInfo_pNext(wide));
        chained |= !chain || chain.value() != 0;
    }
    std::shared_lock shared(m_queue_mutex, std::defer_lock);
    std::unique_lock exclusive(m_queue_mutex, std::defer_lock);
    if (chained) exclusive.lock(); else shared.lock();
    if (!m_devices.contains(device)) return;
    for (u32 i = 0; i < count; ++i) {
        const auto info = infos + u64{i} * stride;
        const auto type = m.memory().read_u32(info + (image ?
            layout::BindImageMemoryInfo_sType(wide) : layout::BindBufferMemoryInfo_sType(wide)));
        const auto chain = m.read_ptr(info + (image ?
            layout::BindImageMemoryInfo_pNext(wide) : layout::BindBufferMemoryInfo_pNext(wide)));
        const auto resource = m.memory().read_u64(info + (image ?
            layout::BindImageMemoryInfo_image(wide) : layout::BindBufferMemoryInfo_buffer(wide)));
        const auto memory = m.memory().read_u64(info + (image ?
            layout::BindImageMemoryInfo_memory(wide) : layout::BindBufferMemoryInfo_memory(wide)));
        const auto offset = m.memory().read_u64(info + (image ?
            layout::BindImageMemoryInfo_memoryOffset(wide) : layout::BindBufferMemoryInfo_memoryOffset(wide)));
        if (!type || !chain || !resource || !memory || !offset ||
            type.value() != (image ? layout::BindImageMemoryInfo_type : layout::BindBufferMemoryInfo_type)) return;
        // VUID-VkBindBufferMemoryInfo-pNext-pNext / VkBindImageMemoryInfo-pNext-pNext.
        // Device-group binds on this one-device group name device 0 only
        // (VkBind*MemoryDeviceGroupInfo: deviceIndexCount 0 or 1); split-
        // instance regions need SPLIT_INSTANCE_BIND_REGIONS images, which are
        // not offered (VUID-VkBindImageMemoryInfo-pNext-01627);
        // VkBindImagePlaneMemoryInfo needs a DISJOINT image (-pNext-01618),
        // also not offered. VkBindMemoryStatus (maintenance6) is skipped.
        u64 swapchain = 0;
        u32 swapchain_index = 0;
        const bool walked = vulkan_chain::walk(m, chain.value(), [&](u32 kind, GuestAddr node) {
            const bool buffer_group = !image && kind == layout::BindBufferMemoryDeviceGroupInfo_type;
            const bool image_group = image && kind == layout::BindImageMemoryDeviceGroupInfo_type;
            if (buffer_group || image_group) {
                const auto indices_count = m.memory().read_u32(node + (image_group ?
                    layout::BindImageMemoryDeviceGroupInfo_deviceIndexCount(wide) :
                    layout::BindBufferMemoryDeviceGroupInfo_deviceIndexCount(wide)));
                const auto indices = m.read_ptr(node + (image_group ?
                    layout::BindImageMemoryDeviceGroupInfo_pDeviceIndices(wide) :
                    layout::BindBufferMemoryDeviceGroupInfo_pDeviceIndices(wide)));
                if (!indices_count || !indices || indices_count.value() > 1) return false;
                if (indices_count.value()) {
                    const auto first = m.memory().read_u32(indices.value());
                    if (!indices.value() || !first || first.value() != 0) return false;
                }
                if (image_group) {
                    const auto regions = m.memory().read_u32(
                        node + layout::BindImageMemoryDeviceGroupInfo_splitInstanceBindRegionCount(wide));
                    if (!regions || regions.value()) return false;
                }
            } else if (image && kind == layout::BindImageMemorySwapchainInfoKHR_type) {
                const auto chain_handle = m.memory().read_u64(node + layout::BindImageMemorySwapchainInfoKHR_swapchain(wide));
                const auto index = m.memory().read_u32(node + layout::BindImageMemorySwapchainInfoKHR_imageIndex(wide));
                if (!chain_handle || !index || !chain_handle.value()) return false;
                swapchain = chain_handle.value();
                swapchain_index = index.value();
            } else if (image && kind == layout::BindImagePlaneMemoryInfo_type) {
                return false;
            }
            return true;
        });
        if (!walked) return;
        u32 result = layout::validation_failed;
        if (swapchain) {
            // VUID-VkBindImageMemoryInfo-pNext-01631: memory is VK_NULL_HANDLE;
            // VUID-VkBindImageMemorySwapchainInfoKHR-imageIndex-01644: an image
            // of that swapchain. The image then aliases that swapchain image.
            const auto target_chain = m_swapchains.find(swapchain);
            const auto it = m_images.find(resource.value());
            if (memory.value() || target_chain == m_swapchains.end() || target_chain->second->device != device ||
                swapchain_index >= target_chain->second->images.size() || it == m_images.end() ||
                it->second.device != device || it->second.bound || it->second.swapchain ||
                (it->second.swapchain_binding && it->second.swapchain_binding != swapchain)) return;
            auto target = m_images.find(target_chain->second->images[swapchain_index]);
            if (target == m_images.end() || !target->second.texture) return;
            auto& source = target->second;
            auto& state = it->second;
            if (state.vk_format != source.vk_format || state.width != source.width || state.height != source.height ||
                state.array_layers != source.array_layers || state.mip_levels != 1 || state.samples != 1 ||
                state.image_type != vulkan_instance_layout::image_type_2d || (state.usage & ~source.usage)) return;
            ImageState::TextureDeleter borrowed;
            borrowed.borrowed = true;
            if (!source.texture_owner) {
                auto* raw = source.texture.release();
                source.texture_owner.reset(raw);
                source.texture = decltype(source.texture)(raw, borrowed);
            }
            state.texture_owner = source.texture_owner;
            state.texture = decltype(state.texture)(source.texture_owner.get(), borrowed);
            state.pixel_format = source.pixel_format;
            state.swapchain_binding = swapchain;
            state.bound_memory = 0;
            state.bound_offset = 0;
            state.bound = true;
            result = VK_SUCCESS;
        } else {
            // VUID-VkBindImageMemoryInfo-image-01630: an image created for a
            // swapchain binds only through VkBindImageMemorySwapchainInfoKHR.
            if (image) {
                const auto it = m_images.find(resource.value());
                if (it != m_images.end() && it->second.swapchain_binding) return;
            }
            result = image ? bind_image_memory(device, resource.value(), memory.value(), offset.value()) :
                             bind_buffer_memory(device, resource.value(), memory.value(), offset.value());
        }
        if (result != VK_SUCCESS) { m.set_return(result); return; }
    }
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkBindBufferMemory2(Marshaler& m) { bind_memory2(m, false); }
void VulkanManager::impl_vkBindImageMemory2(Marshaler& m) { bind_memory2(m, true); }


void VulkanManager::impl_vkDestroyImageView(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex);
    usize index = 1;
    const u64 view = read_handle64(m, index);
    const auto it = m_image_views.find(view);
    if (it != m_image_views.end() && it->second.device == m.arg_ptr(0)) m_image_views.bury(view);
}

// =============================================================================
// Render passes
// =============================================================================




void VulkanManager::impl_vkCreateShaderModule(Marshaler& m) {
    namespace layout = vulkan_instance_layout;
    const auto device = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(layout::validation_failed);
    if (!info || !output) return;
    const auto type = m.memory().read_u32(info + layout::ShaderModuleCreateInfo_sType(wide));
    const auto flags = m.memory().read_u32(info + layout::ShaderModuleCreateInfo_flags(wide));
    const auto chain = m.read_ptr(info + layout::ShaderModuleCreateInfo_pNext(wide));
    const auto size = m.read_ptr(info + layout::ShaderModuleCreateInfo_codeSize(wide));
    const auto code = m.read_ptr(info + layout::ShaderModuleCreateInfo_pCode(wide));
    constexpr usize spirv_header_words = 5;
    const auto refuse = [&](const char* why, u64 value = 0) {
        if (log_refusal()) std::fprintf(stderr, "[vulkan] vkCreateShaderModule refused: %s (0x%llx)\n", why,
                               static_cast<unsigned long long>(value));
    };
    if (!type || !flags || !chain || !size || !code || !code.value()) return refuse("unreadable create info");
    if (type.value() != layout::ShaderModuleCreateInfo_type) return refuse("sType", type.value());
    if (flags.value()) return refuse("flags", flags.value());
    if (size.value() % sizeof(u32) || size.value() < spirv_header_words * sizeof(u32)) return refuse("codeSize", size.value());
    if (!m.memory().is_mapped(code.value(), size.value())) return refuse("pCode not mapped for codeSize", size.value());
    // VUID-VkShaderModuleCreateInfo-pNext-pNext lists only extension
    // structures (VkShaderModuleValidationCacheCreateInfoEXT, ...); none is
    // exposed here, so each is skipped (spec "Valid Usage for Structure
    // Pointer Chains"). pAllocator is accepted and not called.
    if (!vulkan_chain::walk(m, chain.value(), [](u32, GuestAddr) { return true; })) return refuse("pNext chain");
    std::lock_guard lock(m_queue_mutex);
    if (!m_devices.contains(device)) return refuse("device");
    ShaderModuleState module;
    module.device = device;
    module.word_count = size.value() / sizeof(u32);
    module.words.reset(new (std::nothrow) u32[module.word_count]);
    if (!module.words) {
        m.set_return(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    if (m.memory().read_bytes(code.value(), reinterpret_cast<Byte*>(module.words.get()), size.value()).is_err()) {
        return refuse("pCode unreadable");
    }
    if (module.words[0] != layout::spirv_magic) return refuse("SPIR-V magic", module.words[0]);

    // Valid Vulkan SPIR-V is required from the guest. Check the binary frame
    // here, before a pipeline passes the copied module to the shared compiler.
    bool shader = false;
    for (usize word = spirv_header_words; word < module.word_count;) {
        const auto instruction = module.words[word];
        const auto count = instruction >> layout::spirv_word_count_shift;
        if (!count || count > module.word_count - word) return refuse("instruction word count at word", word);
        if ((instruction & layout::spirv_opcode_mask) == layout::spirv_op_capability) {
            if (count != 2) return refuse("OpCapability word count", count);
            // Declaring a capability implicitly declares those it depends on
            // (SPIR-V spec, Capability operands): Shader may come through any
            // capability that depends on it.
            static constexpr u32 implies_shader[] = {
#include "winapi/graphics/vulkan/spirv_shader_capabilities.inc"
            };
            static_assert(std::ranges::is_sorted(implies_shader));
            shader |= module.words[word + 1] == layout::spirv_capability_shader ||
                      std::ranges::binary_search(implies_shader, module.words[word + 1]);
        }
        word += count;
    }
    if (!shader) return refuse("no Capability Shader");
    const u64 handle = allocate_handle();
    if (m.write_u64(output, handle).is_err()) return;
    m_shader_modules.emplace(handle, std::move(module));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyShaderModule(Marshaler& m) {
    usize index = 1;
    const u64 module = read_handle64(m, index);
    std::lock_guard lock(m_queue_mutex);
    const auto it = m_shader_modules.find(module);
    if (it != m_shader_modules.end() && it->second.device == m.arg_ptr(0)) {
        m_shader_modules.erase(it);
    }
}


void VulkanManager::impl_vkDestroyPipelineLayout(Marshaler& m) {
    usize index = 1;
    const u64 layout = read_handle64(m, index);
    std::lock_guard lock(m_queue_mutex);
    const auto it = m_pipeline_layouts.find(layout);
    if (it != m_pipeline_layouts.end() && it->second->device == m.arg_ptr(0)) {
        m_pipeline_layouts.erase(it);
    }
}



void VulkanManager::impl_vkDestroyPipeline(Marshaler& m) {
    usize index = 1;
    const u64 pipeline = read_handle64(m, index);
    std::lock_guard lock(m_queue_mutex);
    const auto it = m_pipelines.find(pipeline);
    if (it != m_pipelines.end() && it->second.device == m.arg_ptr(0)) {
        m_pipelines.erase(it);
        ++m_object_epoch;
    }
}

void VulkanManager::impl_vkCreatePipelineCache(Marshaler& m) {
    // VkResult vkCreatePipelineCache(VkDevice, const VkPipelineCacheCreateInfo*,
    //                                const VkAllocationCallbacks*, VkPipelineCache*)
    const u64 device = static_cast<u64>(m.arg_ptr(0));
    const GuestAddr create_info = m.arg_ptr(1);
    const GuestAddr out_cache = m.arg_ptr(3);
    if (out_cache == 0 || create_info == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    (void)m.write_u64(out_cache, 0);
    std::lock_guard lock(m_queue_mutex);
    if (!m_devices.contains(device)) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }

    PipelineCacheState cache;
    cache.device = device;
    const u64 handle = allocate_handle();
    m_pipeline_caches.emplace(handle, cache);
    (void)m.write_u64(out_cache, handle);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyPipelineCache(Marshaler& m) {
    usize index = 1;
    const u64 cache = read_handle64(m, index);
    std::lock_guard lock(m_queue_mutex);
    const auto it = m_pipeline_caches.find(cache);
    if (it != m_pipeline_caches.end() && it->second.device == m.arg_ptr(0)) {
        m_pipeline_caches.erase(it);
    }
}



void VulkanManager::impl_vkCreateDebugReportCallbackEXT(Marshaler& m) {
    // This extension is not advertised or enabled on any instance.
    static std::once_flag unsupported;
    std::call_once(unsupported, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vulkan-1!"
                             "vkCreateDebugReportCallbackEXT: VK_EXT_debug_report\n");
    });
    m.set_return(static_cast<u32>(VK_ERROR_EXTENSION_NOT_PRESENT));
}

void VulkanManager::impl_vkDestroyDebugReportCallbackEXT(Marshaler&) {}

// =============================================================================
// Command pools and buffers
// =============================================================================

void VulkanManager::impl_vkCreateCommandPool(Marshaler& m) {
    std::lock_guard lock(m_queue_mutex);
    // VkResult vkCreateCommandPool(VkDevice, const VkCommandPoolCreateInfo*,
    //                              const VkAllocationCallbacks*, VkCommandPool*)
    const u64 device = static_cast<u64>(m.arg_ptr(0));
    const GuestAddr create_info = m.arg_ptr(1);
    const GuestAddr out_pool = m.arg_ptr(3);
    if (out_pool == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    (void)m.write_u64(out_pool, 0);

    if (!m_devices.contains(device)) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }

    CommandPoolState pool;
    pool.device = device;
    // VkCommandPoolCreateInfo::queueFamilyIndex follows sType, pNext, flags:
    // +16 on 64-bit, +12 on 32-bit.
    if (create_info != 0) {
        const u32 family_offset = m.cpu_is_64bit() ? 16u : 12u;
        const auto family = m.memory().read_u32(create_info + family_offset);
        if (family.is_ok()) pool.queue_family = family.value();
    }

    const u64 handle = allocate_handle();
    m_command_pools.emplace(handle, pool);
    // VkCommandPool is a non-dispatchable handle: always 64-bit, on both
    // bitnesses. Writing it as a pointer would truncate it on x86.
    (void)m.write_u64(out_pool, handle);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyCommandPool(Marshaler& m) {
    std::vector<decltype(m_command_buffers)::node_type> dead;  // destroyed after the lock is released
    std::lock_guard lock(m_queue_mutex);
    // vkDestroyCommandPool(VkDevice, VkCommandPool, const VkAllocationCallbacks*)
    usize index = 1;  // skip the device
    const u64 pool = read_handle64(m, index);
    // Destroying a pool frees every command buffer allocated from it.
    for (auto it = m_command_buffers.begin(); it != m_command_buffers.end();) {
        if (it->second.pool != pool) {
            ++it;
            continue;
        }
        retire_occlusion_counters(it->second);
        release_object(static_cast<GuestAddr>(it->first));
        dead.push_back(m_command_buffers.extract(it++));
    }
    m_command_pools.erase(pool);
}

void VulkanManager::impl_vkResetCommandPool(Marshaler& m) {
    // The recordings, thousands of draws each, destroyed after the lock is
    // released.
    std::vector<std::shared_ptr<::vitreo::graphics::BackendCommandList>> dead;
    // Shared: the pool and its command buffers are externally synchronized
    // (vkResetCommandPool, "Host Synchronization"), and the pool a command
    // buffer is from never changes. A frame resets a pool per recording thread
    // while the others record.
    std::shared_lock lock(m_queue_mutex);
    // vkResetCommandPool(VkDevice, VkCommandPool, VkCommandPoolResetFlags)
    usize index = 1;
    const u64 pool = read_handle64(m, index);
    if (m_command_pools.find(pool) == m_command_pools.end()) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }
    // Of the others only the pool is looked at: their threads are writing.
    std::vector<CommandBufferState_*> buffers;
    for (auto& [handle, buffer] : m_command_buffers) {
        if (buffer.pool == pool) buffers.push_back(&buffer);
    }
    if (std::ranges::any_of(buffers, [](const auto* buffer) { return buffer->state == CommandBufferState::Pending; })) {
        m.set_return(vulkan_instance_layout::validation_failed);
        return;
    }
    // Resetting a pool returns every buffer from it to the initial state - it
    // does not free them, which is the distinction from vkDestroyCommandPool.
    for (CommandBufferState_* buffer : buffers) {
        buffer->state = CommandBufferState::Initial;
        dead.push_back(std::move(buffer->list));
        reset_recording(*buffer);
    }
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkTrimCommandPool(Marshaler& m) {
    // void vkTrimCommandPool(VkDevice, VkCommandPool, VkCommandPoolTrimFlags):
    // returns unused memory: what the reset command buffers left for the next.
    (void)m;
    std::vector<std::shared_ptr<::vitreo::graphics::BackendHeap>> spare;
    std::lock_guard lock(m_spare_uploads_mutex);
    spare.swap(m_spare_uploads);
}

void VulkanManager::terminator_vkAllocateCommandBuffers(Marshaler& m) {
    std::lock_guard lock(m_queue_mutex);
    // VkResult vkAllocateCommandBuffers(VkDevice,
    //     const VkCommandBufferAllocateInfo*, VkCommandBuffer*)
    const u64 device = static_cast<u64>(m.arg_ptr(0));
    const GuestAddr alloc_info = m.arg_ptr(1);
    const GuestAddr out_buffers = m.arg_ptr(2);
    if (alloc_info == 0 || out_buffers == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    const auto owner = m_devices.find(device);
    if (owner == m_devices.end()) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }
    const GuestAddr dispatch = owner->second.layered ? vulkan_layer_layout::icd_loader_magic : owner->second.dispatch;

    // VkCommandBufferAllocateInfo { sType, pNext, VkCommandPool commandPool,
    //   VkCommandBufferLevel level, uint32_t commandBufferCount }
    // commandPool is a non-dispatchable 64-bit handle, so it is 8-byte aligned:
    // +16 on 64-bit, +8 on 32-bit.
    const u32 pool_offset = m.cpu_is_64bit() ? 16u : 8u;
    const auto pool_result = m.memory().read_u64(alloc_info + pool_offset);
    const auto level = m.memory().read_u32(alloc_info + pool_offset + 8);
    const auto count_result = m.memory().read_u32(alloc_info + pool_offset + 12);
    // VUID-VkCommandBufferAllocateInfo-level-parameter.
    if (!level || (level.value() != vulkan_instance_layout::command_primary &&
                   level.value() != vulkan_instance_layout::command_secondary)) {
        m.set_return(vulkan_instance_layout::validation_failed);
        return;
    }
    if (pool_result.is_err() || count_result.is_err()) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    const u64 pool = pool_result.value();
    const u32 count = count_result.value();
    if (m_command_pools.find(pool) == m_command_pools.end()) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }

    for (u32 index = 0; index < count; ++index) {
        CommandBufferState_ buffer;
        buffer.pool = pool;
        buffer.device = device;
        buffer.state = CommandBufferState::Initial;
        buffer.secondary = level.value() == vulkan_instance_layout::command_secondary;
        // A dispatchable object: the device's dispatch key, or ICD_LOADER_MAGIC
        // under a layer chain until the trampoline returns it.
        const u64 handle = allocate_object(m, dispatch);
        if (!handle) {
            for (u32 made = 0; made < index; ++made) {
                const auto earlier = m.read_ptr(out_buffers + made * (m.cpu_is_64bit() ? 8u : 4u));
                if (earlier && m_command_buffers.erase(earlier.value())) {
                    release_object(static_cast<GuestAddr>(earlier.value()));
                }
                (void)m.write_ptr(out_buffers + made * (m.cpu_is_64bit() ? 8u : 4u), 0);
            }
            m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
            return;
        }
        m_command_buffers.emplace(handle, buffer);
        // VkCommandBuffer is dispatchable, so it is pointer-width.
        (void)m.write_ptr(out_buffers + index * (m.cpu_is_64bit() ? 8u : 4u), handle);
    }
    VITREO_TRACE("[vulkan] vkAllocateCommandBuffers count=%u\n", count);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkFreeCommandBuffers(Marshaler& m) {
    std::vector<decltype(m_command_buffers)::node_type> dead;  // destroyed after the lock is released
    std::lock_guard lock(m_queue_mutex);
    // void vkFreeCommandBuffers(VkDevice, VkCommandPool, uint32_t count,
    //                           const VkCommandBuffer*)
    // The pool is 64-bit, so on x86 count and the array sit one slot later
    // than their parameter positions suggest.
    usize index = 1;
    (void)read_handle64(m, index);
    const u32 count = static_cast<u32>(m.arg(index++));
    const GuestAddr buffers = static_cast<GuestAddr>(m.arg(index));
    if (buffers == 0) return;
    const u32 stride = m.cpu_is_64bit() ? 8u : 4u;
    for (u32 slot = 0; slot < count; ++slot) {
        const auto handle = m.read_ptr(buffers + slot * stride);
        if (!handle.is_ok()) continue;
        if (const auto it = m_command_buffers.find(handle.value()); it != m_command_buffers.end()) {
            retire_occlusion_counters(it->second);
            dead.push_back(m_command_buffers.extract(it));
            release_object(static_cast<GuestAddr>(handle.value()));
        }
    }
}

void VulkanManager::impl_vkBeginCommandBuffer(Marshaler& m) {
    // The previous recording, destroyed after the lock is released: it can
    // hold thousands of draws.
    std::shared_ptr<::vitreo::graphics::BackendCommandList> previous;
    // Externally synchronized. The queue threads move it on from Pending.
    std::shared_lock lock(m_queue_mutex);
    const u64 buffer = static_cast<u64>(m.arg_ptr(0));
    auto it = m_command_buffers.find(buffer);
    if (it == m_command_buffers.end()) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }
    namespace layout = vulkan_instance_layout;
    auto& command = it->second;
    m.set_return(layout::validation_failed);
    if (command.state == CommandBufferState::Recording ||
        command.state == CommandBufferState::Pending) return;
    const auto info = m.arg_ptr(1);
    if (!info) return;
    const bool wide = m.cpu_is_64bit();
    const auto type = m.memory().read_u32(info + layout::CommandBufferBeginInfo_sType(wide));
    const auto next = m.read_ptr(info + layout::CommandBufferBeginInfo_pNext(wide));
    const auto usage = m.memory().read_u32(info + layout::CommandBufferBeginInfo_flags(wide));
    if (!type || !next || !usage || type.value() != layout::CommandBufferBeginInfo_type) return;
    // VkDeviceGroupCommandBufferBeginInfo (core 1.1): the initial device mask.
    // In this one-device group it must be 1
    // (VUID-VkDeviceGroupCommandBufferBeginInfo-deviceMask-00106/-00107).
    const bool chain_ok = vulkan_chain::walk(m, next.value(), [&](u32 kind, GuestAddr node) {
        if (kind != layout::DeviceGroupCommandBufferBeginInfo_type) return true;
        const auto mask = m.memory().read_u32(node + layout::DeviceGroupCommandBufferBeginInfo_deviceMask(wide));
        return mask && mask.value() == 1;
    });
    if (!chain_ok) return;
    // VUID-VkCommandBufferBeginInfo-flags-parameter.
    if (usage.value() & ~(layout::command_one_time | layout::command_simultaneous |
                          layout::command_render_pass_continue)) return;
    // pInheritanceInfo is read for secondary command buffers only.
    bool continue_pass = false;
    u64 inherited_pass = 0, inherited_framebuffer = 0;
    u32 inherited_subpass = 0;
    if (command.secondary) {
        const auto inheritance = m.read_ptr(info + layout::CommandBufferBeginInfo_pInheritanceInfo(wide));
        // VUID-vkBeginCommandBuffer-commandBuffer-00051: secondaries name one.
        if (!inheritance || !inheritance.value()) return;
        const GuestAddr at = inheritance.value();
        const auto i_type = m.memory().read_u32(at + layout::CommandBufferInheritanceInfo_sType(wide));
        const auto i_next = m.read_ptr(at + layout::CommandBufferInheritanceInfo_pNext(wide));
        const auto i_pass = m.memory().read_u64(at + layout::CommandBufferInheritanceInfo_renderPass(wide));
        const auto i_subpass = m.memory().read_u32(at + layout::CommandBufferInheritanceInfo_subpass(wide));
        const auto i_fb = m.memory().read_u64(at + layout::CommandBufferInheritanceInfo_framebuffer(wide));
        const auto i_occlusion = m.memory().read_u32(at + layout::CommandBufferInheritanceInfo_occlusionQueryEnable(wide));
        const auto i_query = m.memory().read_u32(at + layout::CommandBufferInheritanceInfo_queryFlags(wide));
        const auto i_stats = m.memory().read_u32(at + layout::CommandBufferInheritanceInfo_pipelineStatistics(wide));
        if (!i_type || !i_next || !i_pass || !i_subpass || !i_fb || !i_occlusion || !i_query || !i_stats ||
            i_type.value() != layout::CommandBufferInheritanceInfo_type) return;
        // Every structure VkCommandBufferInheritanceInfo may chain (conditional
        // rendering, dynamic rendering, QCOM/NV/AMD/NVX/Android infos) belongs to
        // a version or extension this device does not expose: skipped.
        if (!vulkan_chain::walk(m, i_next.value(), [](u32, GuestAddr) { return true; })) return;
        // VUID-VkCommandBufferInheritanceInfo-occlusionQueryEnable-00056 /
        // -queryFlags-00057 (inheritedQueries is not offered) and
        // -pipelineStatistics-02789 (valid VkQueryPipelineStatisticFlagBits).
        // pipelineStatistics needs pipelineStatisticsQuery (-00058), which is
        // offered; like vkCreateQueryPool, the bits are accepted whether or not
        // the application enabled it (statistics.cpp).
        if (i_occlusion.value() || i_query.value() || (i_stats.value() & ~kAllStatistics)) return;
        continue_pass = (usage.value() & layout::command_render_pass_continue) != 0;
        if (continue_pass) {
            // VUID-VkCommandBufferBeginInfo-flags-06000/-06001/-00055.
            const auto pass_it = m_render_passes.find(i_pass.value());
            if (pass_it == m_render_passes.end() || pass_it->second.device != command.device ||
                i_subpass.value() >= pass_it->second.subpasses.size()) return;
            if (i_fb.value()) {
                const auto fb = m_framebuffers.find(i_fb.value());
                if (fb == m_framebuffers.end() || fb->second.device != command.device) return;
            }
            inherited_pass = i_pass.value();
            inherited_subpass = i_subpass.value();
            inherited_framebuffer = i_fb.value();
        }
    }
    previous = std::move(command.list);
    command.list = m_backend->create_command_list();
    if (!command.list) {
        command.state = CommandBufferState::Invalid;
        m.set_return(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    command.usage = usage.value();
    reset_recording(command);
    command.continue_pass = continue_pass;
    command.inherited_pass = inherited_pass;
    command.inherited_subpass = inherited_subpass;
    command.inherited_framebuffer = inherited_framebuffer;
    command.recording_failed = false;
    command.state = CommandBufferState::Recording;
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkEndCommandBuffer(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex);
    const u64 buffer = static_cast<u64>(m.arg_ptr(0));
    auto it = m_command_buffers.find(buffer);
    if (it == m_command_buffers.end() ||
        it->second.state != CommandBufferState::Recording) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }
    // VUID-vkEndCommandBuffer-commandBuffer-00061: no pipeline-statistics
    // query left active.
    if (it->second.recording_failed || it->second.active_pass || it->second.statistics.tally ||
        !it->second.list->close()) {
        if (const auto& failure = it->second.recording_failed; failure && log_refusal()) {
            std::fprintf(stderr, "[vulkan] vkEndCommandBuffer: a recorded command was refused at %s:%u\n",
                         failure.file(), failure.line());
        }
        it->second.state = CommandBufferState::Invalid;
        m.set_return(vulkan_instance_layout::unknown_error);
        return;
    }
    it->second.state = CommandBufferState::Executable;
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkResetCommandBuffer(Marshaler& m) {
    std::shared_ptr<::vitreo::graphics::BackendCommandList> previous;  // destroyed after the lock is released
    // Externally synchronized. The queue threads move it on from Pending.
    std::shared_lock lock(m_queue_mutex);
    const u64 buffer = static_cast<u64>(m.arg_ptr(0));
    auto it = m_command_buffers.find(buffer);
    if (it == m_command_buffers.end()) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }
    if (it->second.state == CommandBufferState::Pending) {
        m.set_return(vulkan_instance_layout::validation_failed);
        return;
    }
    previous = std::move(it->second.list);
    reset_recording(it->second);
    it->second.state = CommandBufferState::Initial;
    m.set_return(VK_SUCCESS);
}


void VulkanManager::impl_vkCmdDispatch(Marshaler& m) { record_dispatch(m, false); }
void VulkanManager::impl_vkCmdDispatchIndirect(Marshaler& m) { record_dispatch(m, true); }
void VulkanManager::impl_vkCmdDispatchBase(Marshaler& m) { record_dispatch(m, false, true); }




void VulkanManager::record_dispatch(Marshaler& m, bool indirect, bool base) {
    namespace l = vulkan_instance_layout;
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() ||
        command->second.state != CommandBufferState::Recording || command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    const auto pipeline = m_pipelines.find(state.compute_pipeline);
    if (state.active_pass || pipeline == m_pipelines.end()) return;

    ::vitreo::graphics::BackendDispatchCall call{};
    // Spec "Synchronization and Cache Control": commands without a dependency
    // between them may overlap or run out of order, and a dispatch's writes,
    // indirect arguments included, reach a later one only through a barrier.
    call.explicit_ordering = true;
    call.indirect_ordered_by_barriers = true;
    call.pipeline = pipeline->second.compute.get();
    // vkCmdDispatchBase: (cb, baseGroupX, baseGroupY, baseGroupZ, groupCountX,
    // groupCountY, groupCountZ). A non-zero base needs a pipeline created
    // with DISPATCH_BASE (VUID-vkCmdDispatchBase-baseGroupX-00427).
    std::array<u32, 3> base_group{};
    if (base) base_group = {m.arg32(1), m.arg32(2), m.arg32(3)};
    if ((base_group[0] || base_group[1] || base_group[2]) && !pipeline->second.dispatch_base) return;
    std::array<u8, max_push_constants + 16> constants{};
    std::memcpy(constants.data(), state.push_constants.data(), max_push_constants);
    std::memcpy(constants.data() + max_push_constants, base_group.data(), sizeof(base_group));
    if (pipeline->second.dispatch_base) {
        call.constants = constants.data();
        call.constants_size = constants.size();
    } else if (pipeline->second.uses_push_constants) {
        call.constants = state.push_constants.data();
        call.constants_size = state.push_constants.size();
    }
    const auto& local = pipeline->second.local_size;
    call.threads_per_group_x = local[0];
    call.threads_per_group_y = local[1];
    call.threads_per_group_z = local[2];
    if (indirect) {
        usize index = 1;
        const auto handle = read_handle64(m, index);
        const auto offset = read_handle64(m, index);
        const auto buffer = m_buffers.find(handle);
        const auto bytes = l::DispatchIndirectCommand_size(m.cpu_is_64bit());
        if (buffer == m_buffers.end() || buffer->second.device != state.device ||
            !(buffer->second.usage & l::buffer_indirect) || !buffer->second.bound ||
            offset % sizeof(u32) || offset > buffer->second.size ||
            bytes > buffer->second.size - offset) return;
        const auto memory = m_allocations.find(buffer->second.bound_memory);
        if (memory == m_allocations.end() || !memory->second.heap || !memory->second.heap->buffer()) return;
        call.indirect = {memory->second.heap->buffer(), buffer->second.bound_offset + offset};
        state.recording->buffers.push_back({handle, offset, offset + bytes});
    } else {
        const usize first = base ? 4 : 1;
        const std::array groups{m.arg32(first), m.arg32(first + 1), m.arg32(first + 2)};
        // VUID-vkCmdDispatch-groupCountX-00386 / vkCmdDispatchBase-groupCountX-00424.
        for (usize axis = 0; axis < groups.size(); ++axis) {
            if (groups[axis] > compute_group_count[axis] - std::min(compute_group_count[axis], base_group[axis])) return;
        }
        if (!groups[0] || !groups[1] || !groups[2]) {
            state.recording_failed = false;
            return;
        }
        call.group_count_x = groups[0];
        call.group_count_y = groups[1];
        call.group_count_z = groups[2];
    }
    // Every set of the pipeline's layout: its argument buffer, and the
    // dynamic offsets in msl_options order. The offsets live in the command
    // buffer's upload blocks, as a draw's do: the dispatch reads them when
    // the command buffer executes, which may be after many other submissions.
    // (A buffer made here and destroyed on return gave its pooled slot back
    // to later recordings before this one ran.)
    BoundTables tables;
    if (!bound_tables(state, false, *pipeline->second.layout, pipeline->second.used_sets, tables)) return;
    call.descriptor_tables = tables.tables;
    if (!tables.dynamic_offsets.empty()) {
        const usize bytes = tables.dynamic_offsets.size() * sizeof(u32);
        const auto span = upload(state, bytes);
        if (!span) return;
        std::memcpy(span->host, tables.dynamic_offsets.data(), bytes);
        call.buffers[::vitreo::graphics::BACKEND_VULKAN_DYNAMIC_OFFSETS_BUFFER_INDEX] = span->buffer;
        call.buffer_offsets[::vitreo::graphics::BACKEND_VULKAN_DYNAMIC_OFFSETS_BUFFER_INDEX] = span->offset;
    }
    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return;
    // An active pipeline-statistics query counts the dispatch (statistics.cpp).
    const std::array<u32, 3> groups{call.group_count_x, call.group_count_y, call.group_count_z};
    if (!count_dispatch_statistics(state, local, groups, call.indirect.buffer, call.indirect.offset)) return;
    if (switches::vulkan::vulkan_dispatch_trace.enabled()) trace_dispatch(state, pipeline->second, call);
    if (m_backend->dispatch(call)) state.recording_failed = false;
}

void VulkanManager::trace_dispatch(const CommandBufferState_& state, const PipelineState& pipeline,
                                   const ::vitreo::graphics::BackendDispatchCall& call) const {
    namespace l = vulkan_instance_layout;
    // The first few dispatches of each pipeline: enough to see its inputs
    // without a line for every dispatch of every frame.
    constexpr u32 kPerPipeline = 6;
    static std::mutex mutex;
    static std::map<std::string, u32> printed;
    {
        std::lock_guard lock(mutex);
        if (++printed[pipeline.entry] > kPerPipeline) return;
    }
    char text[96];
    std::string line = "[vulkan] dispatch " + pipeline.entry;
    if (call.indirect.buffer) {
        std::snprintf(text, sizeof(text), " local=%ux%ux%u indirect", call.threads_per_group_x,
                      call.threads_per_group_y, call.threads_per_group_z);
    } else {
        std::snprintf(text, sizeof(text), " local=%ux%ux%u groups=%ux%ux%u", call.threads_per_group_x,
                      call.threads_per_group_y, call.threads_per_group_z, call.group_count_x, call.group_count_y,
                      call.group_count_z);
    }
    line += text;
    for (u32 index = 0; index < pipeline.layout->sets.size() && index < state.descriptor_sets.size(); ++index) {
        if (!(pipeline.used_sets & (1u << index))) continue;
        const auto& bound = state.descriptor_sets[index];
        const auto* const set = bound.set;
        if (set == nullptr || set->handle() != bound.handle) continue;
        u32 dynamic_index = 0;
        for (const auto& [number, entry] : set->layout->bindings) {
            const bool dynamic = l::descriptor_uniform_buffer_dynamic == entry.type ||
                                 l::descriptor_storage_buffer_dynamic == entry.type;
            const u32 dynamic_first = dynamic_index;
            if (dynamic) dynamic_index += entry.count;
            if (entry.type != l::descriptor_uniform_buffer_dynamic && entry.type != l::descriptor_uniform_buffer) continue;
            for (u32 element = 0; element < entry.count; ++element) {
                const auto& descriptor = set->descriptors[entry.descriptor_first + element];
                if (!descriptor.written) continue;
                u64 offset = descriptor.offset;
                if (dynamic && dynamic_first + element < bound.dynamic_offsets.size()) {
                    offset += bound.dynamic_offsets[dynamic_first + element];
                }
                std::snprintf(text, sizeof(text), " | s%u b%u[%u]+%llu:", index, number, element,
                              static_cast<unsigned long long>(offset));
                line += text;
                const auto buffer = m_buffers.find(descriptor.buffer);
                if (buffer == m_buffers.end() || offset >= buffer->second.size) continue;
                const auto memory = m_allocations.find(buffer->second.bound_memory);
                if (memory == m_allocations.end() || !memory->second.heap) continue;
                const auto* host = static_cast<const u8*>(memory->second.heap->host_pointer());
                if (!host) {
                    line += " (not host-visible)";
                    continue;
                }
                const u64 range = descriptor.whole_size ? buffer->second.size - descriptor.offset : descriptor.range;
                const u64 at = buffer->second.bound_offset + offset;
                const u64 words = std::min<u64>({range, buffer->second.size - offset, 256}) / sizeof(u32);
                if (at + words * sizeof(u32) > memory->second.heap->size()) continue;
                for (u64 word = 0; word < words; ++word) {
                    u32 value = 0;
                    std::memcpy(&value, host + at + word * sizeof(u32), sizeof(value));
                    std::snprintf(text, sizeof(text), " %x", value);
                    line += text;
                }
            }
        }
    }
    std::fprintf(stderr, "%s\n", line.c_str());
}



void VulkanManager::impl_vkCmdUpdateBuffer(Marshaler& m) { record_buffer_write(m, false); }
void VulkanManager::impl_vkCmdFillBuffer(Marshaler& m) { record_buffer_write(m, true); }

void VulkanManager::record_buffer_write(Marshaler& m, bool fill) {
    namespace layout = vulkan_instance_layout;
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() ||
        command->second.state != CommandBufferState::Recording) return;
    auto& state = command->second;
    if (state.recording_failed) return;
    if (state.active_pass) { state.recording_failed = true; return; }
    state.recording_failed = true;

    usize index = 1;
    const auto handle = read_handle64(m, index);
    const auto offset = read_handle64(m, index);
    auto size = read_handle64(m, index);
    const auto buffer = m_buffers.find(handle);
    if (buffer == m_buffers.end() || buffer->second.device != state.device ||
        !buffer->second.bound || !(buffer->second.usage & layout::buffer_transfer_dst) ||
        offset >= buffer->second.size || offset % 4) return;
    const auto remaining = buffer->second.size - offset;
    if (fill && size == std::numeric_limits<u64>::max()) size = remaining & ~u64{3};
    else if (!size || size > remaining || size % 4) return;
    constexpr u64 max_update_bytes = 65536; // vkCmdUpdateBuffer-dataSize-00037
    if (!fill && size > max_update_bytes) return;
    const auto allocation = m_allocations.find(buffer->second.bound_memory);
    if (allocation == m_allocations.end()) return;
    auto* destination = allocation->second.heap->buffer();
    const auto destination_offset = buffer->second.bound_offset + offset;

    if (!size) {
        state.recording_failed = false;
        return;
    }
    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return;
    const u32 pattern = fill ? m.arg32(index) : 0;
    const u8 first_byte = static_cast<u8>(pattern);
    if (fill && pattern == u32{first_byte} * 0x01010101u &&
        m_backend->fill_buffer_region(destination, destination_offset, size, first_byte)) {
        state.recording->buffers.push_back({handle, offset, offset + size});
        state.recording_failed = false;
        return;
    }

    // Capture guest update data now. The shared command list retains the native
    // backing of each recorded copy, including temporary staging buffers.
    const auto staging_size = static_cast<usize>(std::min(size, max_update_bytes));
    std::vector<u32> staging(staging_size / sizeof(u32), pattern);
    if (!fill && m.memory().read_bytes(m.arg_ptr(index),
        reinterpret_cast<Byte*>(staging.data()), staging_size).is_err()) return;
    ::vitreo::graphics::BackendBufferDesc desc{};
    desc.byte_width = staging_size;
    auto source = m_backend->create_buffer(desc, staging.data());
    if (!source) {
        VITREO_TRACE("[vulkan] buffer write could not allocate staging storage\n");
        return;
    }
    for (u64 written = 0; written < size;) {
        const auto bytes = std::min<u64>(staging_size, size - written);
        if (!m_backend->copy_buffer_region(destination, destination_offset + written,
                                           source.get(), 0, bytes)) return;
        written += bytes;
    }
    state.recording->buffers.push_back({handle, offset, offset + size});
    state.recording_failed = false;
}

void VulkanManager::impl_vkCmdCopyBuffer(Marshaler& m) {
    namespace layout = vulkan_instance_layout;
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() ||
        command->second.state != CommandBufferState::Recording) return;
    auto& state = command->second;
    if (state.recording_failed) return;
    if (state.active_pass) { state.recording_failed = true; return; }
    state.recording_failed = true;
    usize index = 1;
    const auto src = m_buffers.find(read_handle64(m, index));
    const auto dst = m_buffers.find(read_handle64(m, index));
    const auto count = m.arg32(index++);
    const auto regions = m.arg_ptr(index);
    if (src == m_buffers.end() || dst == m_buffers.end() || !count || !regions ||
        src->second.device != state.device || dst->second.device != state.device ||
        !src->second.bound || !dst->second.bound ||
        !(src->second.usage & layout::buffer_transfer_src) ||
        !(dst->second.usage & layout::buffer_transfer_dst)) return;
    const auto src_memory = m_allocations.find(src->second.bound_memory);
    const auto dst_memory = m_allocations.find(dst->second.bound_memory);
    if (src_memory == m_allocations.end() || dst_memory == m_allocations.end()) return;

    struct CopyRegion { u64 source, destination, bytes; };
    std::vector<CopyRegion> copies;
    const bool wide = m.cpu_is_64bit();
    for (u32 i = 0; i < count; ++i) {
        const auto region = regions + u64{i} * layout::BufferCopy_size(wide);
        const auto from = m.memory().read_u64(region + layout::BufferCopy_srcOffset(wide));
        const auto to = m.memory().read_u64(region + layout::BufferCopy_dstOffset(wide));
        const auto bytes = m.memory().read_u64(region + layout::BufferCopy_size_member(wide));
        if (!from || !to || !bytes || !bytes.value() ||
            from.value() >= src->second.size || bytes.value() > src->second.size - from.value() ||
            to.value() >= dst->second.size || bytes.value() > dst->second.size - to.value()) return;
        copies.push_back({src->second.bound_offset + from.value(),
                          dst->second.bound_offset + to.value(), bytes.value()});
    }

    std::ranges::sort(copies, {}, &CopyRegion::destination);
    for (usize i = 1; i < copies.size(); ++i) {
        if (copies[i].destination < copies[i - 1].destination + copies[i - 1].bytes) return;
    }
    if (src_memory == dst_memory) {
        for (const auto& copy : copies) {
            const auto next = std::ranges::partition_point(copies, [&](const CopyRegion& other) {
                return other.destination + other.bytes <= copy.source;
            });
            if (next != copies.end() && next->destination < copy.source + copy.bytes) return;
        }
    }

    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return;
    for (const auto& copy : copies) {
        if (!m_backend->copy_buffer_region(dst_memory->second.heap->buffer(), copy.destination,
                                           src_memory->second.heap->buffer(), copy.source, copy.bytes)) {
            VITREO_TRACE("[vulkan] vkCmdCopyBuffer could not record backend copy\n");
            return;
        }
    }
    for (const auto& copy : copies) {
        const u64 from = copy.source - src->second.bound_offset, to = copy.destination - dst->second.bound_offset;
        state.recording->buffers.push_back({src->first, from, from + copy.bytes});
        state.recording->buffers.push_back({dst->first, to, to + copy.bytes});
    }
    state.recording_failed = false;
}





void VulkanManager::impl_vkGetImageSubresourceLayout(Marshaler& m) {
    namespace layout = vulkan_instance_layout;
    std::shared_lock lock(m_queue_mutex);
    usize index = 1;
    const auto image = m_images.find(read_handle64(m, index));
    const auto subresource = m.arg_ptr(index++);
    const auto output = m.arg_ptr(index);
    const bool wide = m.cpu_is_64bit();
    if (image == m_images.end() || image->second.device != m.arg_ptr(0) ||
        !image->second.linear_tiling || !subresource || !output) return;
    const auto aspect = m.memory().read_u32(subresource + layout::ImageSubresource_aspectMask(wide));
    const auto mip = m.memory().read_u32(subresource + layout::ImageSubresource_mipLevel(wide));
    const auto layer = m.memory().read_u32(subresource + layout::ImageSubresource_arrayLayer(wide));
    const auto& state = image->second;
    if (!aspect || !mip || !layer || aspect.value() != layout::aspect_color || mip.value() >= state.mip_levels ||
        layer.value() >= state.array_layers || mip.value() >= state.linear_levels.size()) return;
    const auto& level = state.linear_levels[mip.value()];
    const bool volume = state.image_type == layout::image_type_3d;
    (void)m.write_u64(output + layout::SubresourceLayout_offset(wide),
                      level.offset + u64{layer.value()} * level.array_pitch);
    (void)m.write_u64(output + layout::SubresourceLayout_size(wide), level.array_pitch);
    (void)m.write_u64(output + layout::SubresourceLayout_rowPitch(wide), level.row_pitch);
    // arrayPitch is defined for array images, depthPitch for 3D images.
    (void)m.write_u64(output + layout::SubresourceLayout_arrayPitch(wide),
                      state.array_layers > 1 ? level.array_pitch : 0);
    (void)m.write_u64(output + layout::SubresourceLayout_depthPitch(wide), volume ? level.depth_pitch : 0);
}


// =============================================================================
// Thunk table
// =============================================================================

bool VulkanManager::bound_tables(const CommandBufferState_& state, bool graphics, const PipelineLayoutState& layout,
                                 u32 used_sets, BoundTables& result) const {
    namespace l = vulkan_instance_layout;
    const auto& bound = graphics ? state.graphics_descriptor_sets : state.descriptor_sets;
    result.tables = {};
    result.dynamic_offsets.clear();
    result.sets = 0;
    for (u32 index = 0; index < layout.sets.size(); ++index) {
        const auto& binding = bound[index];
        // VUID-vkCmdDraw-None-08600 / vkCmdDispatch-None-08600: each set the
        // bound shaders statically use is bound with a layout compatible for
        // it. A set they do not use may be unbound: its table stays empty,
        // and its dynamic descriptors keep their places in the offset buffer
        // (each shader reads its offsets at fixed indices).
        const bool compatible = binding.prefix && binding.prefix == layout.prefixes[index];
        const u32 dynamic_count = layout.sets[index]->dynamic_count;
        if (!(used_sets & (1u << index)) && !compatible) {
            result.dynamic_offsets.insert(result.dynamic_offsets.end(), dynamic_count, 0u);
            continue;
        }
        if (!compatible) return false;
        const auto* const set = binding.set;
        // A set updated after it was bound invalidates the command buffer.
        if (set->handle() != binding.handle || binding.generation != set->generation) return false;
        result.tables[index] = set->table.get();
        result.sets |= 1u << index;
        // The bound set's layout is identically defined to this one's (it
        // is compatible), so its offsets are this set's dynamic descriptors.
        if (binding.dynamic_offsets.size() != dynamic_count) return false;
        result.dynamic_offsets.insert(result.dynamic_offsets.end(), binding.dynamic_offsets.begin(),
                                      binding.dynamic_offsets.end());
    }
    return true;
}

// Exports whose x86 argument bytes come from the SDK decoration table.
static void add_sdk_decorated_vulkan_exports(DllExports& exports, VulkanManager& mgr) {
    const auto add = [&exports](const char* name, ApiHandler handler) {
        exports.entries.push_back({name, 0, std::move(handler), vulkan_commands::stdcall_bytes(name)});
    };
    add("vkCreateBufferView", [&mgr](Marshaler& m) { mgr.impl_vkCreateBufferView(m); });
    add("vkDestroyBufferView", [&mgr](Marshaler& m) { mgr.impl_vkDestroyBufferView(m); });
    add("vkCreateDescriptorUpdateTemplate", [&mgr](Marshaler& m) { mgr.impl_vkCreateDescriptorUpdateTemplate(m); });
    add("vkDestroyDescriptorUpdateTemplate", [&mgr](Marshaler& m) { mgr.impl_vkDestroyDescriptorUpdateTemplate(m); });
    add("vkUpdateDescriptorSetWithTemplate", [&mgr](Marshaler& m) { mgr.impl_vkUpdateDescriptorSetWithTemplate(m); });
    add("vkGetDescriptorSetLayoutSupport", [&mgr](Marshaler& m) { mgr.impl_vkGetDescriptorSetLayoutSupport(m); });
    add("vkCreateRenderPass2", [&mgr](Marshaler& m) { mgr.impl_vkCreateRenderPass2(m); });
    add("vkCmdBeginRenderPass2", [&mgr](Marshaler& m) { mgr.impl_vkCmdBeginRenderPass2(m); });
    add("vkCmdNextSubpass", [&mgr](Marshaler& m) { mgr.impl_vkCmdNextSubpass(m); });
    add("vkCmdNextSubpass2", [&mgr](Marshaler& m) { mgr.impl_vkCmdNextSubpass2(m); });
    add("vkCmdEndRenderPass2", [&mgr](Marshaler& m) { mgr.impl_vkCmdEndRenderPass2(m); });
    add("vkGetRenderAreaGranularity", [&mgr](Marshaler& m) { mgr.impl_vkGetRenderAreaGranularity(m); });
    add("vkCreateSampler", [&mgr](Marshaler& m) { mgr.impl_vkCreateSampler(m); });
    add("vkDestroySampler", [&mgr](Marshaler& m) { mgr.impl_vkDestroySampler(m); });
    add("vkGetPipelineCacheData", [&mgr](Marshaler& m) { mgr.impl_vkGetPipelineCacheData(m); });
    add("vkMergePipelineCaches", [&mgr](Marshaler& m) { mgr.impl_vkMergePipelineCaches(m); });
    add("vkGetBufferDeviceAddress", [&mgr](Marshaler& m) { mgr.impl_vkGetBufferDeviceAddress(m); });
    add("vkGetBufferOpaqueCaptureAddress", [&mgr](Marshaler& m) { mgr.impl_vkGetBufferOpaqueCaptureAddress(m); });
    add("vkGetDeviceMemoryOpaqueCaptureAddress", [&mgr](Marshaler& m) { mgr.impl_vkGetDeviceMemoryOpaqueCaptureAddress(m); });
    add("vkGetDeviceMemoryCommitment", [&mgr](Marshaler& m) { mgr.impl_vkGetDeviceMemoryCommitment(m); });
    add("vkTrimCommandPool", [&mgr](Marshaler& m) { mgr.impl_vkTrimCommandPool(m); });
    add("vkGetDeviceGroupPeerMemoryFeatures", [&mgr](Marshaler& m) { mgr.impl_vkGetDeviceGroupPeerMemoryFeatures(m); });
    add("vkCmdSetDeviceMask", [&mgr](Marshaler& m) { mgr.impl_vkCmdSetDeviceMask(m); });
    add("vkQueueBindSparse", [&mgr](Marshaler& m) { mgr.impl_vkQueueBindSparse(m); });
    add("vkCreateSamplerYcbcrConversion", [&mgr](Marshaler& m) { mgr.impl_vkCreateSamplerYcbcrConversion(m); });
    add("vkDestroySamplerYcbcrConversion", [&mgr](Marshaler& m) { mgr.impl_vkDestroySamplerYcbcrConversion(m); });
    add("vkGetSemaphoreCounterValue", [&mgr](Marshaler& m) { mgr.impl_vkGetSemaphoreCounterValue(m); });
    add("vkWaitSemaphores", [&mgr](Marshaler& m) { mgr.impl_vkWaitSemaphores(m); });
    add("vkSignalSemaphore", [&mgr](Marshaler& m) { mgr.impl_vkSignalSemaphore(m); });
    add("vkCmdDispatchBase", [&mgr](Marshaler& m) { mgr.impl_vkCmdDispatchBase(m); });
    add("vkCreateEvent", [&mgr](Marshaler& m) { mgr.impl_vkCreateEvent(m); });
    add("vkDestroyEvent", [&mgr](Marshaler& m) { mgr.impl_vkDestroyEvent(m); });
    add("vkGetEventStatus", [&mgr](Marshaler& m) { mgr.impl_vkGetEventStatus(m); });
    add("vkSetEvent", [&mgr](Marshaler& m) { mgr.impl_vkSetEvent(m); });
    add("vkResetEvent", [&mgr](Marshaler& m) { mgr.impl_vkResetEvent(m); });
    add("vkCmdSetEvent", [&mgr](Marshaler& m) { mgr.impl_vkCmdSetEvent(m); });
    add("vkCmdResetEvent", [&mgr](Marshaler& m) { mgr.impl_vkCmdResetEvent(m); });
    add("vkCmdWaitEvents", [&mgr](Marshaler& m) { mgr.impl_vkCmdWaitEvents(m); });
    add("vkCreateQueryPool", [&mgr](Marshaler& m) { mgr.impl_vkCreateQueryPool(m); });
    add("vkDestroyQueryPool", [&mgr](Marshaler& m) { mgr.impl_vkDestroyQueryPool(m); });
    add("vkGetQueryPoolResults", [&mgr](Marshaler& m) { mgr.impl_vkGetQueryPoolResults(m); });
    add("vkResetQueryPool", [&mgr](Marshaler& m) { mgr.impl_vkResetQueryPool(m); });
    add("vkCmdResetQueryPool", [&mgr](Marshaler& m) { mgr.impl_vkCmdResetQueryPool(m); });
    add("vkCmdBeginQuery", [&mgr](Marshaler& m) { mgr.impl_vkCmdBeginQuery(m); });
    add("vkCmdEndQuery", [&mgr](Marshaler& m) { mgr.impl_vkCmdEndQuery(m); });
    add("vkCmdWriteTimestamp", [&mgr](Marshaler& m) { mgr.impl_vkCmdWriteTimestamp(m); });
    add("vkCmdCopyQueryPoolResults", [&mgr](Marshaler& m) { mgr.impl_vkCmdCopyQueryPoolResults(m); });
    add("vkCmdExecuteCommands", [&mgr](Marshaler& m) { mgr.impl_vkCmdExecuteCommands(m); });
    add("vkCmdBlitImage", [&mgr](Marshaler& m) { mgr.impl_vkCmdBlitImage(m); });
    add("vkCmdClearDepthStencilImage", [&mgr](Marshaler& m) { mgr.impl_vkCmdClearDepthStencilImage(m); });
    add("vkCmdClearAttachments", [&mgr](Marshaler& m) { mgr.impl_vkCmdClearAttachments(m); });
    add("vkCmdResolveImage", [&mgr](Marshaler& m) { mgr.impl_vkCmdResolveImage(m); });
    add("vkCmdBindVertexBuffers", [&mgr](Marshaler& m) { mgr.impl_vkCmdBindVertexBuffers(m); });
    add("vkCmdBindIndexBuffer", [&mgr](Marshaler& m) { mgr.impl_vkCmdBindIndexBuffer(m); });
    add("vkCmdSetViewport", [&mgr](Marshaler& m) { mgr.impl_vkCmdSetViewport(m); });
    add("vkCmdSetScissor", [&mgr](Marshaler& m) { mgr.impl_vkCmdSetScissor(m); });
    add("vkCmdSetLineWidth", [&mgr](Marshaler& m) { mgr.impl_vkCmdSetLineWidth(m); });
    add("vkCmdSetDepthBias", [&mgr](Marshaler& m) { mgr.impl_vkCmdSetDepthBias(m); });
    add("vkCmdSetBlendConstants", [&mgr](Marshaler& m) { mgr.impl_vkCmdSetBlendConstants(m); });
    add("vkCmdSetDepthBounds", [&mgr](Marshaler& m) { mgr.impl_vkCmdSetDepthBounds(m); });
    add("vkCmdSetStencilCompareMask", [&mgr](Marshaler& m) { mgr.impl_vkCmdSetStencilCompareMask(m); });
    add("vkCmdSetStencilWriteMask", [&mgr](Marshaler& m) { mgr.impl_vkCmdSetStencilWriteMask(m); });
    add("vkCmdSetStencilReference", [&mgr](Marshaler& m) { mgr.impl_vkCmdSetStencilReference(m); });
    add("vkCmdDraw", [&mgr](Marshaler& m) { mgr.impl_vkCmdDraw(m); });
    add("vkCmdDrawIndexed", [&mgr](Marshaler& m) { mgr.impl_vkCmdDrawIndexed(m); });
    add("vkCmdDrawIndirect", [&mgr](Marshaler& m) { mgr.impl_vkCmdDrawIndirect(m); });
    add("vkCmdDrawIndexedIndirect", [&mgr](Marshaler& m) { mgr.impl_vkCmdDrawIndexedIndirect(m); });
    add("vkCmdDrawIndirectCount", [&mgr](Marshaler& m) { mgr.impl_vkCmdDrawIndirectCount(m); });
    add("vkCmdDrawIndexedIndirectCount", [&mgr](Marshaler& m) { mgr.impl_vkCmdDrawIndexedIndirectCount(m); });
}

static void add_instance_and_device_vulkan_exports(DllExports& exports, VulkanManager& mgr) {
    // Vulkan uses the C calling convention on Windows (VKAPI_CALL is __stdcall
    // on 32-bit), so stdcall_bytes must match each function's argument count.
    exports.entries.push_back({"vkGetInstanceProcAddr", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetInstanceProcAddr(m); }, 8});
    exports.entries.push_back({"vkEnumerateInstanceVersion", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkEnumerateInstanceVersion(m); }, 4});
    exports.entries.push_back({"vkEnumerateInstanceExtensionProperties", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkEnumerateInstanceExtensionProperties(m); }, 12});
    exports.entries.push_back({"vkEnumerateInstanceLayerProperties", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkEnumerateInstanceLayerProperties(m); }, 8});
    exports.entries.push_back({"vkCreateInstance", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateInstance(m); }, 12});
    exports.entries.push_back({"vkDestroyInstance", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyInstance(m); }, 8});
    exports.entries.push_back({"vkEnumeratePhysicalDevices", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkEnumeratePhysicalDevices(m); }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceProperties", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceProperties(m); }, 8});
    exports.entries.push_back({"vkGetPhysicalDeviceFeatures", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceFeatures(m); }, 8});
    exports.entries.push_back({"vkGetPhysicalDeviceQueueFamilyProperties", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceQueueFamilyProperties(m); }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceMemoryProperties", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceMemoryProperties(m); }, 8});
    exports.entries.push_back({"vkEnumerateDeviceExtensionProperties", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkEnumerateDeviceExtensionProperties(m); }, 16});
    exports.entries.push_back({"vkEnumerateDeviceLayerProperties", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkEnumerateDeviceLayerProperties(m); }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceFormatProperties", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceFormatProperties(m); }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceImageFormatProperties", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceImageFormatProperties(m); }, 28});
    exports.entries.push_back({"vkGetPhysicalDeviceSparseImageFormatProperties", 0,
        [&mgr](Marshaler& m) {
            mgr.impl_vkGetPhysicalDeviceSparseImageFormatProperties(m);
        }, 32});
    exports.entries.push_back({"vkEnumeratePhysicalDeviceGroups", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkEnumeratePhysicalDeviceGroups(m); }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceExternalBufferProperties", 0,
        [&mgr](Marshaler& m) {
            mgr.impl_vkGetPhysicalDeviceExternalBufferProperties(m);
        }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceExternalFenceProperties", 0,
        [&mgr](Marshaler& m) {
            mgr.impl_vkGetPhysicalDeviceExternalFenceProperties(m);
        }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceExternalSemaphoreProperties", 0,
        [&mgr](Marshaler& m) {
            mgr.impl_vkGetPhysicalDeviceExternalSemaphoreProperties(m);
        }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceFeatures2", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceFeatures2(m); }, 8});
    exports.entries.push_back({"vkGetPhysicalDeviceFormatProperties2", 0,
        [&mgr](Marshaler& m) {
            mgr.impl_vkGetPhysicalDeviceFormatProperties2(m);
        }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceImageFormatProperties2", 0,
        [&mgr](Marshaler& m) {
            mgr.impl_vkGetPhysicalDeviceImageFormatProperties2(m);
        }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceMemoryProperties2", 0,
        [&mgr](Marshaler& m) {
            mgr.impl_vkGetPhysicalDeviceMemoryProperties2(m);
        }, 8});
    exports.entries.push_back({"vkGetPhysicalDeviceProperties2", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceProperties2(m); }, 8});
    exports.entries.push_back({"vkGetPhysicalDeviceQueueFamilyProperties2", 0,
        [&mgr](Marshaler& m) {
            mgr.impl_vkGetPhysicalDeviceQueueFamilyProperties2(m);
        }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceSparseImageFormatProperties2", 0,
        [&mgr](Marshaler& m) {
            mgr.impl_vkGetPhysicalDeviceSparseImageFormatProperties2(m);
        }, 16});
    exports.entries.push_back({"vkCreateDevice", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateDevice(m); }, 16});
    exports.entries.push_back({"vkDestroyDevice", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyDevice(m); }, 8});
    exports.entries.push_back({"vkGetDeviceProcAddr", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetDeviceProcAddr(m); }, 8});
    exports.entries.push_back({"vkGetDeviceQueue", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetDeviceQueue(m); }, 16});
    exports.entries.push_back({"vkGetDeviceQueue2", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetDeviceQueue2(m); }, 12});
    exports.entries.push_back({"vkDeviceWaitIdle", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDeviceWaitIdle(m); }, 4});
    exports.entries.push_back({"vkQueueWaitIdle", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkQueueWaitIdle(m); }, 4});
    exports.entries.push_back({"vkCreateFence", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateFence(m); }, 16});
    exports.entries.push_back({"vkDestroyFence", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyFence(m); }, 16});
    exports.entries.push_back({"vkGetFenceStatus", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetFenceStatus(m); }, 12});
    exports.entries.push_back({"vkResetFences", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkResetFences(m); }, 12});
    exports.entries.push_back({"vkWaitForFences", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkWaitForFences(m); }, 24});
    exports.entries.push_back({"vkCmdPipelineBarrier", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdPipelineBarrier(m); }, 40});
    exports.entries.push_back({"vkGetImageSubresourceLayout", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetImageSubresourceLayout(m); }, 20});
    exports.entries.push_back({"vkCreateWin32SurfaceKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateWin32SurfaceKHR(m); }, 16});
    exports.entries.push_back({"vkDestroySurfaceKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroySurfaceKHR(m); }, 16});
    exports.entries.push_back({"vkGetPhysicalDeviceWin32PresentationSupportKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceWin32PresentationSupportKHR(m); }, 8});
    exports.entries.push_back({"vkGetPhysicalDeviceSurfaceSupportKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceSurfaceSupportKHR(m); }, 20});
    exports.entries.push_back({"vkGetPhysicalDeviceSurfaceCapabilitiesKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m); }, 16});
    exports.entries.push_back({"vkGetPhysicalDeviceSurfaceFormatsKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceSurfaceFormatsKHR(m); }, 20});
    exports.entries.push_back({"vkGetPhysicalDeviceSurfacePresentModesKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceSurfacePresentModesKHR(m); }, 20});
    exports.entries.push_back({"vkGetPhysicalDeviceSurfacePresentModes2EXT", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceSurfacePresentModes2EXT(m); }, 16});
    exports.entries.push_back({"vkGetDeviceGroupSurfacePresentModes2EXT", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetDeviceGroupSurfacePresentModes2EXT(m); }, 12});
    exports.entries.push_back({"vkAcquireFullScreenExclusiveModeEXT", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkAcquireFullScreenExclusiveModeEXT(m); }, 12});
    exports.entries.push_back({"vkReleaseFullScreenExclusiveModeEXT", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkReleaseFullScreenExclusiveModeEXT(m); }, 12});
    exports.entries.push_back({"vkCreateSwapchainKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateSwapchainKHR(m); }, 16});
    exports.entries.push_back({"vkDestroySwapchainKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroySwapchainKHR(m); }, 16});
    exports.entries.push_back({"vkGetSwapchainImagesKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetSwapchainImagesKHR(m); }, 20});
    exports.entries.push_back({"vkAcquireNextImageKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkAcquireNextImageKHR(m); }, 40});
    exports.entries.push_back({"vkAcquireNextImage2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkAcquireNextImage2KHR(m); }, 12});
    exports.entries.push_back({"vkGetDeviceGroupPresentCapabilitiesKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetDeviceGroupPresentCapabilitiesKHR(m); }, 8});
    exports.entries.push_back({"vkGetDeviceGroupSurfacePresentModesKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetDeviceGroupSurfacePresentModesKHR(m); }, 16});
    exports.entries.push_back({"vkGetPhysicalDevicePresentRectanglesKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDevicePresentRectanglesKHR(m); }, 20});
    exports.entries.push_back({"vkQueuePresentKHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkQueuePresentKHR(m); }, 8});
    exports.entries.push_back({"vkCreateSemaphore", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateSemaphore(m); }, 16});
    exports.entries.push_back({"vkDestroySemaphore", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroySemaphore(m); }, 16});
    exports.entries.push_back({"vkGetPhysicalDeviceFeatures2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceFeatures2(m); }, 8});
    exports.entries.push_back({"vkGetPhysicalDeviceFormatProperties2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceFormatProperties2(m); }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceImageFormatProperties2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceImageFormatProperties2(m); }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceMemoryProperties2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceMemoryProperties2(m); }, 8});
    exports.entries.push_back({"vkGetPhysicalDeviceProperties2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceProperties2(m); }, 8});
    exports.entries.push_back({"vkGetPhysicalDeviceQueueFamilyProperties2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceQueueFamilyProperties2(m); }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceSparseImageFormatProperties2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceSparseImageFormatProperties2(m); }, 16});
    exports.entries.push_back({"vkGetPhysicalDeviceSurfaceCapabilities2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceSurfaceCapabilities2KHR(m); }, 12});
    exports.entries.push_back({"vkGetPhysicalDeviceSurfaceFormats2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetPhysicalDeviceSurfaceFormats2KHR(m); }, 16});
    exports.entries.push_back({"vkGetBufferMemoryRequirements2", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetBufferMemoryRequirements2(m); }, 12});
    exports.entries.push_back({"vkGetBufferMemoryRequirements2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetBufferMemoryRequirements2(m); }, 12});
    exports.entries.push_back({"vkGetImageMemoryRequirements2", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetImageMemoryRequirements2(m); }, 12});
    exports.entries.push_back({"vkGetImageMemoryRequirements2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetImageMemoryRequirements2(m); }, 12});
    exports.entries.push_back({"vkGetImageSparseMemoryRequirements2", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetImageSparseMemoryRequirements2(m); }, 16});
    exports.entries.push_back({"vkGetImageSparseMemoryRequirements", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetImageSparseMemoryRequirements(m); }, 20});
    exports.entries.push_back({"vkGetImageSparseMemoryRequirements2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetImageSparseMemoryRequirements2(m); }, 16});
    exports.entries.push_back({"vkBindBufferMemory2", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkBindBufferMemory2(m); }, 12});
    exports.entries.push_back({"vkBindBufferMemory2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkBindBufferMemory2(m); }, 12});
    exports.entries.push_back({"vkBindImageMemory2", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkBindImageMemory2(m); }, 12});
    exports.entries.push_back({"vkBindImageMemory2KHR", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkBindImageMemory2(m); }, 12});
    exports.entries.push_back({"vkCmdClearColorImage", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdClearColorImage(m); }, 28});
    exports.entries.push_back({"vkCmdBeginRenderPass", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdBeginRenderPass(m); }, 12});
    exports.entries.push_back({"vkCmdEndRenderPass", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdEndRenderPass(m); }, 4});
    exports.entries.push_back({"vkCmdUpdateBuffer", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdUpdateBuffer(m); }, 32});
    exports.entries.push_back({"vkCmdFillBuffer", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdFillBuffer(m); }, 32});
    exports.entries.push_back({"vkCmdCopyBuffer", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdCopyBuffer(m); }, 28});
    exports.entries.push_back({"vkCmdCopyBufferToImage", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdCopyBufferToImage(m); }, 32});
    exports.entries.push_back({"vkCmdCopyImage", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdCopyImage(m); }, 36});
    exports.entries.push_back({"vkCmdCopyImageToBuffer", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdCopyImageToBuffer(m); }, 32});
    exports.entries.push_back({"vkQueueSubmit", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkQueueSubmit(m); }, 20});
    exports.entries.push_back({"vkCreateCommandPool", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateCommandPool(m); }, 16});
    exports.entries.push_back({"vkDestroyCommandPool", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyCommandPool(m); }, 16});
    exports.entries.push_back({"vkResetCommandPool", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkResetCommandPool(m); }, 16});
    exports.entries.push_back({"vkAllocateCommandBuffers", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkAllocateCommandBuffers(m); }, 12});
    exports.entries.push_back({"vkFreeCommandBuffers", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkFreeCommandBuffers(m); }, 20});
    exports.entries.push_back({"vkBeginCommandBuffer", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkBeginCommandBuffer(m); }, 8});
    exports.entries.push_back({"vkEndCommandBuffer", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkEndCommandBuffer(m); }, 4});
    exports.entries.push_back({"vkResetCommandBuffer", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkResetCommandBuffer(m); }, 8});
}

static void add_memory_and_resource_vulkan_exports(DllExports& exports, VulkanManager& mgr) {
    // Memory and buffers. The x86 byte counts include the extra slot each
    // 64-bit VkDeviceSize / non-dispatchable handle occupies.
    exports.entries.push_back({"vkAllocateMemory", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkAllocateMemory(m); }, 16});
    exports.entries.push_back({"vkFreeMemory", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkFreeMemory(m); }, 16});
    exports.entries.push_back({"vkMapMemory", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkMapMemory(m); }, 36});
    exports.entries.push_back({"vkUnmapMemory", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkUnmapMemory(m); }, 12});
    exports.entries.push_back({"vkFlushMappedMemoryRanges", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkFlushMappedMemoryRanges(m); }, 12});
    exports.entries.push_back({"vkInvalidateMappedMemoryRanges", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkInvalidateMappedMemoryRanges(m); }, 12});
    exports.entries.push_back({"vkCreateBuffer", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateBuffer(m); }, 16});
    exports.entries.push_back({"vkDestroyBuffer", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyBuffer(m); }, 16});
    exports.entries.push_back({"vkGetBufferMemoryRequirements", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetBufferMemoryRequirements(m); }, 16});
    exports.entries.push_back({"vkBindBufferMemory", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkBindBufferMemory(m); }, 28});

    // Images and image views.
    exports.entries.push_back({"vkCreateImage", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateImage(m); }, 16});
    exports.entries.push_back({"vkDestroyImage", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyImage(m); }, 16});
    exports.entries.push_back({"vkGetImageMemoryRequirements", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkGetImageMemoryRequirements(m); }, 16});
    exports.entries.push_back({"vkBindImageMemory", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkBindImageMemory(m); }, 28});
    exports.entries.push_back({"vkCreateImageView", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateImageView(m); }, 16});
    exports.entries.push_back({"vkDestroyImageView", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyImageView(m); }, 16});
    exports.entries.push_back({"vkCreateRenderPass", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateRenderPass(m); }, 16});
    exports.entries.push_back({"vkDestroyRenderPass", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyRenderPass(m); }, 16});
    exports.entries.push_back({"vkCreateShaderModule", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateShaderModule(m); }, 16});
    exports.entries.push_back({"vkDestroyShaderModule", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyShaderModule(m); }, 16});
    exports.entries.push_back({"vkCreatePipelineLayout", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreatePipelineLayout(m); }, 16});
    exports.entries.push_back({"vkDestroyPipelineLayout", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyPipelineLayout(m); }, 16});
    // VkPipelineCache is 64-bit, so x86 stdcall is 4+8+4+4+4+4 = 28.
    exports.entries.push_back({"vkCreateGraphicsPipelines", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateGraphicsPipelines(m); }, 28});
    exports.entries.push_back({"vkCreateComputePipelines", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateComputePipelines(m); }, 28});
    exports.entries.push_back({"vkCmdBindPipeline", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdBindPipeline(m); }, 16});
    exports.entries.push_back({"vkCmdDispatch", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdDispatch(m); }, 16});
    exports.entries.push_back({"vkCmdDispatchIndirect", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdDispatchIndirect(m); }, 20});
    exports.entries.push_back({"vkCmdPushConstants", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdPushConstants(m); }, 28});
    exports.entries.push_back({"vkCreateDescriptorSetLayout", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateDescriptorSetLayout(m); }, 16});
    exports.entries.push_back({"vkDestroyDescriptorSetLayout", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyDescriptorSetLayout(m); }, 16});
    exports.entries.push_back({"vkCreateDescriptorPool", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateDescriptorPool(m); }, 16});
    exports.entries.push_back({"vkDestroyDescriptorPool", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyDescriptorPool(m); }, 16});
    exports.entries.push_back({"vkResetDescriptorPool", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkResetDescriptorPool(m); }, 16});
    exports.entries.push_back({"vkAllocateDescriptorSets", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkAllocateDescriptorSets(m); }, 12});
    exports.entries.push_back({"vkFreeDescriptorSets", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkFreeDescriptorSets(m); }, 20});
    exports.entries.push_back({"vkUpdateDescriptorSets", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkUpdateDescriptorSets(m); }, 20});
    exports.entries.push_back({"vkCmdBindDescriptorSets", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCmdBindDescriptorSets(m); }, 36});
    exports.entries.push_back({"vkDestroyPipeline", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyPipeline(m); }, 16});
    exports.entries.push_back({"vkCreatePipelineCache", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreatePipelineCache(m); }, 16});
    exports.entries.push_back({"vkDestroyPipelineCache", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyPipelineCache(m); }, 16});
    exports.entries.push_back({"vkCreateFramebuffer", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateFramebuffer(m); }, 16});
    exports.entries.push_back({"vkDestroyFramebuffer", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyFramebuffer(m); }, 16});
    exports.entries.push_back({"vkCreateDebugReportCallbackEXT", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkCreateDebugReportCallbackEXT(m); }, 16});
    exports.entries.push_back({"vkDestroyDebugReportCallbackEXT", 0,
        [&mgr](Marshaler& m) { mgr.impl_vkDestroyDebugReportCallbackEXT(m); }, 16});
}

static void wrap_vulkan_result_handlers(DllExports& exports) {
    // Name the first failing VkResult (negative) of each command that returns
    // one: the application only reports a generic graphics error.
    for (auto& entry : exports.entries) {
        if (!entry.handler || !vulkan_commands::returns_result(entry.name)) continue;
        entry.handler = [inner = std::move(entry.handler), name = entry.name](Marshaler& m) {
            inner(m);
            const auto result = static_cast<i32>(static_cast<u32>(m.return_value()));
            if (result >= 0) return;
            static std::mutex mutex;
            static std::set<std::pair<std::string, i32>> reported;
            std::lock_guard lock(mutex);
            if (reported.emplace(name, result).second) {
                std::fprintf(stderr, "[vulkan] %s -> VkResult %d\n", name.c_str(), result);
            }
        };
    }
}

static void add_vulkan_layer_entries(DllExports& exports, VulkanManager& mgr) {
    // The Khronos loader's layer architecture (layers.cpp). Every export is a
    // trampoline; each also has an internal terminator entry, the guest
    // address a layer chain ends at. Terminators whose work differs from the
    // export's:
    using Member = void (VulkanManager::*)(Marshaler&);
    static const std::map<std::string_view, Member> terminators = {
        {"vkCreateInstance", &VulkanManager::terminator_vkCreateInstance},
        {"vkDestroyInstance", &VulkanManager::terminator_vkDestroyInstance},
        {"vkGetInstanceProcAddr", &VulkanManager::terminator_vkGetInstanceProcAddr},
        {"vkGetDeviceProcAddr", &VulkanManager::terminator_vkGetDeviceProcAddr},
        {"vkCreateDevice", &VulkanManager::terminator_vkCreateDevice},
        {"vkDestroyDevice", &VulkanManager::terminator_vkDestroyDevice},
        {"vkEnumerateDeviceExtensionProperties", &VulkanManager::terminator_vkEnumerateDeviceExtensionProperties},
        {"vkGetDeviceQueue", &VulkanManager::terminator_vkGetDeviceQueue},
        {"vkGetDeviceQueue2", &VulkanManager::terminator_vkGetDeviceQueue2},
        {"vkAllocateCommandBuffers", &VulkanManager::terminator_vkAllocateCommandBuffers},
    };
    // Exports whose trampoline is their own code rather than the generic
    // jump through the handle's dispatch table.
    static const std::set<std::string_view> own_trampoline = {
        "vkCreateInstance", "vkDestroyInstance", "vkGetInstanceProcAddr", "vkGetDeviceProcAddr",
        "vkCreateDevice", "vkDestroyDevice", "vkEnumerateDeviceExtensionProperties",
        "vkEnumerateDeviceLayerProperties", "vkGetDeviceQueue", "vkGetDeviceQueue2", "vkAllocateCommandBuffers",
        "vkEnumerateInstanceExtensionProperties", "vkEnumerateInstanceLayerProperties", "vkEnumerateInstanceVersion",
    };
    const auto member = [&mgr](Member function) -> ExportHandler {
        return [&mgr, function](Marshaler& m) { (mgr.*function)(m); };
    };
    std::vector<ExportEntry> internal;
    for (auto& entry : exports.entries) {
        const u32 index = mgr.register_export(entry.name);
        const auto special = terminators.find(entry.name);
        ExportEntry terminator{std::string(VulkanManager::kTerminatorPrefix) + entry.name, 0,
                               special != terminators.end() ? member(special->second) : entry.handler,
                               entry.stdcall_bytes};
        terminator.internal = true;
        internal.push_back(std::move(terminator));
        if (!own_trampoline.contains(entry.name)) {
            entry.handler = [&mgr, index, inner = std::move(entry.handler)](Marshaler& m) {
                if (!mgr.route_to_chain(m, index)) inner(m);
            };
        }
    }
    const auto add_internal = [&internal](std::string name, ExportHandler handler, u16 stdcall_bytes) {
        ExportEntry entry{std::move(name), 0, std::move(handler), stdcall_bytes};
        entry.internal = true;
        internal.push_back(std::move(entry));
    };
    const std::string terminator(VulkanManager::kTerminatorPrefix), loader(VulkanManager::kLoaderPrefix);
    add_internal(terminator + "vk_layerGetPhysicalDeviceProcAddr",
                 member(&VulkanManager::terminator_vk_layerGetPhysicalDeviceProcAddr), 8);
    // The pre-instance chains' last links: (chain, the command's parameters).
    add_internal("vitreo.vulkan.pre_terminator.vkEnumerateInstanceExtensionProperties",
                 member(&VulkanManager::pre_terminator_vkEnumerateInstanceExtensionProperties), 16);
    add_internal("vitreo.vulkan.pre_terminator.vkEnumerateInstanceLayerProperties",
                 member(&VulkanManager::pre_terminator_vkEnumerateInstanceLayerProperties), 12);
    add_internal("vitreo.vulkan.pre_terminator.vkEnumerateInstanceVersion",
                 member(&VulkanManager::pre_terminator_vkEnumerateInstanceVersion), 8);
    // vk_layer.h PFN_vkSetInstanceLoaderData / PFN_vkSetDeviceLoaderData /
    // PFN_vkLayerCreateDevice / PFN_vkLayerDestroyDevice.
    add_internal(loader + "vkSetInstanceLoaderData", member(&VulkanManager::loader_vkSetInstanceLoaderData), 8);
    add_internal(loader + "vkSetDeviceLoaderData", member(&VulkanManager::loader_vkSetDeviceLoaderData), 8);
    add_internal(loader + "vkLayerCreateDevice", member(&VulkanManager::loader_vkLayerCreateDevice), 28);
    add_internal(loader + "vkLayerDestroyDevice", member(&VulkanManager::loader_vkLayerDestroyDevice), 12);
    for (u32 slot = 0; slot < VulkanManager::kUnknownDeviceSlots; ++slot) {
        // A command of unknown signature: the slot only ever tail-jumps.
        add_internal("vitreo.vulkan.unknown_device." + std::to_string(slot),
                     [&mgr, slot](Marshaler& m) { mgr.unknown_device_command(m, slot); }, 0);
    }
    for (auto& entry : internal) exports.entries.push_back(std::move(entry));
}

DllExports create_vulkan_thunks(VulkanManager& mgr) {
    DllExports exports;
    add_sdk_decorated_vulkan_exports(exports, mgr);
    add_instance_and_device_vulkan_exports(exports, mgr);
    add_memory_and_resource_vulkan_exports(exports, mgr);
    wrap_vulkan_result_handlers(exports);
    add_vulkan_layer_entries(exports, mgr);
    apply_in_chain_classes(exports, VulkanManager::kTerminatorPrefix);
    return exports;
}

} // namespace vitreo::winapi::vulkan
