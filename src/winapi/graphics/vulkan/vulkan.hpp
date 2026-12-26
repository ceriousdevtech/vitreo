// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file vulkan.hpp
/// @brief vulkan-1.dll loader and instance/physical-device layer.
///
/// On Windows `vulkan-1.dll` is the Khronos loader, shipped by the GPU driver
/// rather than by the application. Guests reach it two ways: a link-time import,
/// or - far more commonly - `LoadLibrary("vulkan-1.dll")` followed by
/// `GetProcAddress("vkGetInstanceProcAddr")` and dynamic resolution of
/// everything else through that one entry point. A dynamic loader takes the
/// second path.
///
/// Scope: this layer reports what Vitreo can actually back. The physical device
/// is the real Metal GPU, with its real name and unified-memory topology.
/// Instance/device enumeration, one Metal-backed queue, command-buffer
/// lifecycle, memory, buffers, a limited image path, render-pass objects,
/// and opaque shader-module / pipeline-layout / pipeline handles are
/// implemented.
/// Formats, extensions, sparse resources, descriptors, draw commands,
/// surfaces, and presentation remain unavailable unless explicitly
/// implemented; their probes return null, zero capabilities, or the relevant
/// Vulkan failure instead of claiming support.

#include <bit>
#include <vitreo/common.hpp>
#include <vitreo/wait_trace.hpp>
#include "winapi/graphics/dxgi/dxgi_exclusive_fullscreen.hpp"
#include "winapi/graphics/vulkan/handle_table.hpp"
#include "winapi/graphics/vulkan/recorded_sets.hpp"
#include "winapi/graphics/vulkan/stable_handle_table.hpp"
#include "winapi/graphics/vulkan/state_mutex.hpp"
#include "winapi/graphics/vulkan/refusal_log.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "graphics/contracts/backend_command_stream.hpp"
#include "graphics/contracts/format_converter.hpp"
#include "graphics/contracts/backend_render_state.hpp"
#include "graphics/contracts/backend_bindings.hpp"
#include "graphics/contracts/backend_pipeline.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "graphics/shaders/spirv_geometry_stage.hpp"
#include "graphics/shaders/spirv_tessellation_stage.hpp"
#include "graphics/shaders/spirv_vertex_pull.hpp"
#include "winapi/graphics/vulkan/layer_manifest.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <shared_mutex>
#include <deque>
#include <functional>
#include <future>
#include <thread>
#include <tuple>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo { class GuestMemory; }
namespace vitreo::graphics {
class BackendHeap;
class BackendTexture2D;
class BackendTexture3D;
class BackendCommandList;
class BackendSwapChain;
class GraphicsBackendDevice;
struct BackendDispatchCall;
class GpuCompletion;
class BackendComputePipeline;
class BackendDescriptorTable;
struct BackendDrawCall;
struct BackendRenderPassDesc;
class BackendTextureBuffer;
} // namespace vitreo::graphics

namespace vitreo::winapi::inline vulkan {

/// What wait_trace calls a fence: its handle, apart from any host address.
constexpr u64 fence_trace_key(u64 fence) noexcept { return fence ^ 0xFE4C'E000'0000'0000ull; }

// =============================================================================
// Vulkan constants
// =============================================================================

constexpr u32 VK_SUCCESS = 0;
constexpr u32 VK_INCOMPLETE = 5;
constexpr i32 VK_ERROR_OUT_OF_HOST_MEMORY = -1;
constexpr i32 VK_ERROR_INITIALIZATION_FAILED = -3;
constexpr i32 VK_ERROR_LAYER_NOT_PRESENT = -6;
constexpr i32 VK_ERROR_EXTENSION_NOT_PRESENT = -7;
constexpr i32 VK_ERROR_FORMAT_NOT_SUPPORTED = -11;
constexpr i32 VK_ERROR_INCOMPATIBLE_DRIVER = -9;

/// VK_MAKE_API_VERSION(0, 1, 2, 0). A GPU-topology query requires a 1.2
/// loader and physical device before it will inspect the device. Keep the
/// advertised version tied to the topology/property surface implemented here;
/// unsupported optional features and extensions remain disabled.
constexpr u32 VK_API_VERSION_1_2 = (1u << 22) | (2u << 12);

constexpr u32 VK_MAX_PHYSICAL_DEVICE_NAME_SIZE = 256;
constexpr u32 VK_MAX_MEMORY_TYPES = 32;
constexpr u32 VK_MAX_MEMORY_HEAPS = 16;
constexpr u32 VK_UUID_SIZE = 16;

/// VkPhysicalDeviceType
constexpr u32 VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU = 2;

/// Apple's PCI vendor ID, as Vulkan drivers on Apple hardware report it.
constexpr u32 VK_VENDOR_ID_APPLE = 0x106B;

/// VkQueueFlagBits
constexpr u32 VK_QUEUE_GRAPHICS_BIT = 0x1;
constexpr u32 VK_QUEUE_COMPUTE_BIT = 0x2;
constexpr u32 VK_QUEUE_TRANSFER_BIT = 0x4;

/// VkMemoryPropertyFlagBits (write_physical_device_memory_properties).
constexpr u32 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 0x1;
constexpr u32 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x2;
constexpr u32 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x4;
constexpr u32 VK_MEMORY_HEAP_DEVICE_LOCAL_BIT = 0x1;

/// Byte offsets within VkPhysicalDeviceProperties. The struct is identical on
/// 32- and 64-bit because every member is a fixed-width scalar or array.
constexpr u32 VK_PDP_OFFSET_API_VERSION = 0;
constexpr u32 VK_PDP_OFFSET_DRIVER_VERSION = 4;
constexpr u32 VK_PDP_OFFSET_VENDOR_ID = 8;
constexpr u32 VK_PDP_OFFSET_DEVICE_ID = 12;
constexpr u32 VK_PDP_OFFSET_DEVICE_TYPE = 16;
constexpr u32 VK_PDP_OFFSET_DEVICE_NAME = 20;
constexpr u32 VK_PDP_OFFSET_PIPELINE_CACHE_UUID = 276;
constexpr u32 VK_PDP_OFFSET_LIMITS = 292;
/// sizeof(VkPhysicalDeviceLimits) == 504, sparseProperties adds 5 x VkBool32.
constexpr u32 VK_PDP_SIZE_LIMITS = 504;
constexpr u32 VK_PDP_SIZE = VK_PDP_OFFSET_LIMITS + VK_PDP_SIZE_LIMITS + 20;

// =============================================================================
// VulkanManager
// =============================================================================

namespace vulkan_features {
struct FeatureStruct;
}
namespace vulkan_formats {
struct Format;
}

class VulkanManager {
    /// Of StateMutex::queue, by a call that changes no table of objects.
    using QueueLock = std::unique_lock<StripedRwLock>;

public:
    VulkanManager();
    ~VulkanManager();

    VulkanManager(const VulkanManager&) = delete;
    VulkanManager& operator=(const VulkanManager&) = delete;

    void set_memory(GuestMemory* memory) noexcept { m_memory = memory; }
    void set_backend(::vitreo::graphics::GraphicsBackendDevice& backend) noexcept;
    void set_drawable_lifetime_resolver(
        std::function<std::weak_ptr<const void>(GuestAddr)> resolver) {
        m_drawable_lifetime = std::move(resolver);
    }
    // Staged until a presentation backend can support the extension set.
    void impl_vkCreateWin32SurfaceKHR(Marshaler& m);
    void impl_vkDestroySurfaceKHR(Marshaler& m);
    void impl_vkGetPhysicalDeviceWin32PresentationSupportKHR(Marshaler& m);
    void impl_vkGetPhysicalDeviceSurfaceSupportKHR(Marshaler& m);
    void impl_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(Marshaler& m);
    void impl_vkGetPhysicalDeviceSurfaceFormatsKHR(Marshaler& m);
    void impl_vkGetPhysicalDeviceSurfacePresentModesKHR(Marshaler& m);
    void impl_vkGetPhysicalDeviceSurfaceCapabilities2KHR(Marshaler& m);
    void impl_vkGetPhysicalDeviceSurfaceFormats2KHR(Marshaler& m);
    // VK_EXT_full_screen_exclusive (full_screen_exclusive.cpp).
    void impl_vkGetPhysicalDeviceSurfacePresentModes2EXT(Marshaler& m);
    void impl_vkGetDeviceGroupSurfacePresentModes2EXT(Marshaler& m);
    void impl_vkAcquireFullScreenExclusiveModeEXT(Marshaler& m);
    void impl_vkReleaseFullScreenExclusiveModeEXT(Marshaler& m);
    /// The display an HMONITOR names, as exclusive full-screen needs it.
    struct ExclusiveDisplay {
        /// Its place on the desktop at its own (device-pixel) resolution.
        std::array<i32, 4> output{};
        /// The sizes it can be switched to; empty for a secondary display.
        std::vector<std::pair<u32, u32>> modes;
        /// The mode the application itself has set with ChangeDisplaySettings.
        std::optional<std::pair<u32, u32>> set_mode;
    };
    /// Exclusive full-screen: the display-mode owner every other API uses
    /// (and @p registry, its one-owner rule). Unset: the extension is not offered.
    void set_exclusive_services(dxgi::ExclusiveWindowServices services, dxgi::ExclusiveRegistry& registry,
                                std::function<std::optional<ExclusiveDisplay>(u64 hmonitor)> display) {
        m_exclusive_services = std::move(services);
        m_exclusive_registry = &registry;
        m_exclusive_display = std::move(display);
    }
    void impl_vkCreateSwapchainKHR(Marshaler& m);
    /// VkSwapchainCreateInfoKHR::pNext: the VkDeviceGroupSwapchainCreateInfoKHR
    /// modes (LOCAL when absent), or nullopt when the chain is invalid usage.
    [[nodiscard]] static std::optional<u32> swapchain_chain_modes(Marshaler& m, GuestAddr chain, u32 image_format);
    /// VkPresentInfoKHR::pNext: the VkDeviceGroupPresentInfoKHR mode (LOCAL
    /// when absent), or nullopt when the chain is invalid usage.
    [[nodiscard]] static std::optional<u32> present_chain_mode(Marshaler& m, GuestAddr chain, u32 swapchain_count);
    void impl_vkDestroySwapchainKHR(Marshaler& m);
    void impl_vkGetSwapchainImagesKHR(Marshaler& m);
    void impl_vkAcquireNextImageKHR(Marshaler& m);
    void impl_vkAcquireNextImage2KHR(Marshaler& m);
    void impl_vkGetDeviceGroupPresentCapabilitiesKHR(Marshaler& m);
    void impl_vkGetDeviceGroupSurfacePresentModesKHR(Marshaler& m);
    void impl_vkGetPhysicalDevicePresentRectanglesKHR(Marshaler& m);
    void impl_vkQueuePresentKHR(Marshaler& m);
    void impl_vkCreateSemaphore(Marshaler& m);
    void impl_vkGetSemaphoreCounterValue(Marshaler& m);
    void impl_vkWaitSemaphores(Marshaler& m);
    void impl_vkSignalSemaphore(Marshaler& m);
    void impl_vkDestroySemaphore(Marshaler& m);
    void set_presentation_services(
        std::function<std::optional<std::pair<u32, u32>>(GuestAddr)> size,
        std::function<std::shared_ptr<void>(GuestAddr)> view) {
        m_client_size = std::move(size);
        m_presentation_view = std::move(view);
    }

    /// vkGetInstanceProcAddr resolves names to guest-callable addresses, which
    /// in Vitreo are thunk addresses, so the loader needs the registry.
    void set_thunk_registry(ThunkRegistry* registry) noexcept {
        m_registry = registry;
    }

    // -- Layers (layers.cpp) --------------------------------------------------
    //
    // On Windows vulkan-1.dll is the Khronos loader: it discovers layers from
    // registry manifests and loads layer DLLs between the application and the
    // driver (LoaderInterfaceArchitecture.md, LoaderLayerInterface.md). Here
    // the exports are the loader's trampolines, this manager's own Vulkan is
    // the driver at the bottom of every chain (the terminators: internal
    // entries of vulkan-1.dll named kTerminatorPrefix + command), and guest
    // layer DLLs run in between. Every dispatchable handle (VkInstance,
    // VkPhysicalDevice, VkDevice, VkQueue, VkCommandBuffer) is a guest object
    // whose first pointer is its instance's or device's dispatch key. With no
    // layer active the exports run the implementation directly.

    /// What layer support needs from the process: discovery inputs (registry,
    /// environment, files), DLL loading and calls into guest code.
    struct LayerServices {
        vulkan_layers::DiscoverySources discovery;
        std::function<bool()> elevated;
        std::function<std::string()> executable_path;
        /// LoadLibraryExW(path, flags); 0 on failure.
        std::function<GuestAddr(std::string_view path, u32 flags)> load_library;
        std::function<GuestAddr(GuestAddr module, std::string_view name)> get_proc_address;
        std::function<void(GuestAddr module)> free_library;
        /// Calls guest code (stdcall on x86): (function, args, count, 64-bit).
        std::function<u64(GuestAddr, const u64*, usize, bool)> guest_call;
    };
    void set_layer_services(LayerServices services) { m_layer = std::move(services); }

    /// Internal vulkan-1.dll entries: a terminator per export, and the loader
    /// callbacks it hands layers.
    static constexpr std::string_view kTerminatorPrefix = "vitreo.vulkan.terminator.";
    static constexpr std::string_view kLoaderPrefix = "vitreo.vulkan.loader.";
    /// Generic trampolines for device-extension commands a layer manifest
    /// lists ("entrypoints") that this implementation does not know.
    static constexpr u32 kUnknownDeviceSlots = 64;

    /// Records export `name` (create_vulkan_thunks); its index keys the chain
    /// dispatch tables. Called before any guest code runs.
    u32 register_export(std::string_view name);
    /// The trampoline of an export whose first parameter is dispatchable:
    /// when that handle's dispatch key belongs to a layered instance or
    /// device, continue at the chain's entry for export `index` with the
    /// caller's frame untouched (a tail jump) and return true.
    [[nodiscard]] bool route_to_chain(Marshaler& m, u32 index);
    /// Terminators whose behaviour differs from their export's.
    void terminator_vkCreateInstance(Marshaler& m);
    void terminator_vkDestroyInstance(Marshaler& m);
    void terminator_vkGetInstanceProcAddr(Marshaler& m);
    void terminator_vkGetDeviceProcAddr(Marshaler& m);
    void terminator_vk_layerGetPhysicalDeviceProcAddr(Marshaler& m);
    void terminator_vkCreateDevice(Marshaler& m);
    void terminator_vkDestroyDevice(Marshaler& m);
    void terminator_vkEnumerateDeviceExtensionProperties(Marshaler& m);
    void terminator_vkGetDeviceQueue(Marshaler& m);
    void terminator_vkGetDeviceQueue2(Marshaler& m);
    void terminator_vkAllocateCommandBuffers(Marshaler& m);
    /// Ends of the pre-instance chains (VkEnumerateInstance*Chain): the
    /// chain pointer comes first, the command's own parameters follow.
    void pre_terminator_vkEnumerateInstanceExtensionProperties(Marshaler& m);
    void pre_terminator_vkEnumerateInstanceLayerProperties(Marshaler& m);
    void pre_terminator_vkEnumerateInstanceVersion(Marshaler& m);
    /// VK_LOADER_DATA_CALLBACK and VK_LOADER_LAYER_CREATE_DEVICE_CALLBACK.
    void loader_vkSetInstanceLoaderData(Marshaler& m);
    void loader_vkSetDeviceLoaderData(Marshaler& m);
    void loader_vkLayerCreateDevice(Marshaler& m);
    void loader_vkLayerDestroyDevice(Marshaler& m);
    void unknown_device_command(Marshaler& m, u32 slot);
    /// Test observability: dispatch chains currently registered.
    [[nodiscard]] usize layered_chain_count() const noexcept {
        return m_chain_count.load(std::memory_order_relaxed);
    }

    // -- Loader / instance --
    void impl_vkGetInstanceProcAddr(Marshaler& m);
    void impl_vkEnumerateInstanceVersion(Marshaler& m);
    void impl_vkEnumerateInstanceExtensionProperties(Marshaler& m);
    void impl_vkEnumerateInstanceLayerProperties(Marshaler& m);
    void impl_vkCreateInstance(Marshaler& m);
    void impl_vkDestroyInstance(Marshaler& m);

    // -- Physical device --
    void impl_vkEnumeratePhysicalDevices(Marshaler& m);
    void impl_vkGetPhysicalDeviceProperties(Marshaler& m);
    void impl_vkGetPhysicalDeviceFeatures(Marshaler& m);
    void impl_vkGetPhysicalDeviceQueueFamilyProperties(Marshaler& m);
    void impl_vkGetPhysicalDeviceMemoryProperties(Marshaler& m);
    void impl_vkEnumerateDeviceExtensionProperties(Marshaler& m);
    void impl_vkEnumerateDeviceLayerProperties(Marshaler& m);
    void impl_vkGetPhysicalDeviceFormatProperties(Marshaler& m);
    void impl_vkGetPhysicalDeviceImageFormatProperties(Marshaler& m);
    void impl_vkGetPhysicalDeviceSparseImageFormatProperties(Marshaler& m);
    void impl_vkEnumeratePhysicalDeviceGroups(Marshaler& m);
    void impl_vkGetPhysicalDeviceExternalBufferProperties(Marshaler& m);
    void impl_vkGetPhysicalDeviceExternalFenceProperties(Marshaler& m);
    void impl_vkGetPhysicalDeviceExternalSemaphoreProperties(Marshaler& m);
    void impl_vkGetPhysicalDeviceFeatures2(Marshaler& m);
    void impl_vkGetPhysicalDeviceFormatProperties2(Marshaler& m);
    void impl_vkGetPhysicalDeviceImageFormatProperties2(Marshaler& m);
    void impl_vkGetPhysicalDeviceMemoryProperties2(Marshaler& m);
    void impl_vkGetPhysicalDeviceProperties2(Marshaler& m);
    void impl_vkGetPhysicalDeviceQueueFamilyProperties2(Marshaler& m);
    void impl_vkGetPhysicalDeviceSparseImageFormatProperties2(Marshaler& m);

    // -- Logical device --
    void impl_vkCreateDevice(Marshaler& m);
    void impl_vkDestroyDevice(Marshaler& m);
    void impl_vkGetDeviceProcAddr(Marshaler& m);
    void impl_vkGetDeviceQueue(Marshaler& m);
    void impl_vkGetDeviceQueue2(Marshaler& m);
    void impl_vkDeviceWaitIdle(Marshaler& m);
    void impl_vkQueueWaitIdle(Marshaler& m);
    void impl_vkQueueSubmit(Marshaler& m);
    void impl_vkCreateFence(Marshaler& m);
    void impl_vkDestroyFence(Marshaler& m);
    void impl_vkGetFenceStatus(Marshaler& m);
    void impl_vkResetFences(Marshaler& m);
    void impl_vkWaitForFences(Marshaler& m);

    // -- Device memory and buffers --
    void impl_vkAllocateMemory(Marshaler& m);
    void impl_vkFreeMemory(Marshaler& m);
    void impl_vkMapMemory(Marshaler& m);
    void impl_vkUnmapMemory(Marshaler& m);
    void impl_vkFlushMappedMemoryRanges(Marshaler& m);
    void impl_vkInvalidateMappedMemoryRanges(Marshaler& m);
    void impl_vkCreateBuffer(Marshaler& m);
    void impl_vkDestroyBuffer(Marshaler& m);
    void impl_vkGetBufferMemoryRequirements(Marshaler& m);
    void impl_vkBindBufferMemory(Marshaler& m);

    // -- Images and image views --
    void impl_vkCreateImage(Marshaler& m);
    void impl_vkDestroyImage(Marshaler& m);
    void impl_vkGetImageMemoryRequirements(Marshaler& m);
    void impl_vkBindImageMemory(Marshaler& m);
    void impl_vkCreateImageView(Marshaler& m);
    void impl_vkDestroyImageView(Marshaler& m);

    // -- Render passes and pipeline objects --
    void impl_vkCreateRenderPass(Marshaler& m);
    void impl_vkCreateRenderPass2(Marshaler& m);
    void impl_vkCmdBeginRenderPass2(Marshaler& m);
    void impl_vkCmdNextSubpass(Marshaler& m);
    void impl_vkCmdNextSubpass2(Marshaler& m);
    void impl_vkCmdEndRenderPass2(Marshaler& m);
    void impl_vkGetRenderAreaGranularity(Marshaler& m);
    void impl_vkCmdBeginRenderPass(Marshaler& m);
    void impl_vkCmdEndRenderPass(Marshaler& m);
    void impl_vkDestroyRenderPass(Marshaler& m);
    void impl_vkCreateShaderModule(Marshaler& m);
    void impl_vkDestroyShaderModule(Marshaler& m);
    void impl_vkCreatePipelineLayout(Marshaler& m);
    void impl_vkDestroyPipelineLayout(Marshaler& m);
    void impl_vkCreateGraphicsPipelines(Marshaler& m);
    void impl_vkCreateComputePipelines(Marshaler& m);
    void impl_vkCreateDescriptorSetLayout(Marshaler& m);
    void impl_vkDestroyDescriptorSetLayout(Marshaler& m);
    void impl_vkCreateDescriptorPool(Marshaler& m);
    void impl_vkDestroyDescriptorPool(Marshaler& m);
    void impl_vkResetDescriptorPool(Marshaler& m);
    void impl_vkAllocateDescriptorSets(Marshaler& m);
    void impl_vkFreeDescriptorSets(Marshaler& m);
    void impl_vkUpdateDescriptorSets(Marshaler& m);
    void impl_vkCmdBindPipeline(Marshaler& m);
    void impl_vkCmdBindVertexBuffers(Marshaler& m);
    void impl_vkCmdBindIndexBuffer(Marshaler& m);
    void impl_vkCmdSetViewport(Marshaler& m);
    void impl_vkCmdSetScissor(Marshaler& m);
    void impl_vkCmdSetLineWidth(Marshaler& m);
    void impl_vkCmdSetDepthBias(Marshaler& m);
    void impl_vkCmdSetBlendConstants(Marshaler& m);
    void impl_vkCmdSetDepthBounds(Marshaler& m);
    void impl_vkCmdSetStencilCompareMask(Marshaler& m);
    void impl_vkCmdSetStencilWriteMask(Marshaler& m);
    void impl_vkCmdSetStencilReference(Marshaler& m);
    void impl_vkCmdDraw(Marshaler& m);
    void impl_vkCmdDrawIndexed(Marshaler& m);
    void impl_vkCmdDrawIndirect(Marshaler& m);
    void impl_vkCmdDrawIndexedIndirect(Marshaler& m);
    void impl_vkCmdDrawIndirectCount(Marshaler& m);
    void impl_vkCmdDrawIndexedIndirectCount(Marshaler& m);
    void impl_vkCmdDispatch(Marshaler& m);
    void impl_vkCmdDispatchIndirect(Marshaler& m);
    void impl_vkCmdDispatchBase(Marshaler& m);
    void impl_vkCmdPushConstants(Marshaler& m);
    void impl_vkCmdBindDescriptorSets(Marshaler& m);
    void impl_vkDestroyPipeline(Marshaler& m);
    void impl_vkCreatePipelineCache(Marshaler& m);
    void impl_vkDestroyPipelineCache(Marshaler& m);
    void impl_vkCreateFramebuffer(Marshaler& m);
    void impl_vkDestroyFramebuffer(Marshaler& m);
    void impl_vkCreateBufferView(Marshaler& m);
    void impl_vkDestroyBufferView(Marshaler& m);
    void impl_vkCreateDescriptorUpdateTemplate(Marshaler& m);
    void impl_vkDestroyDescriptorUpdateTemplate(Marshaler& m);
    void impl_vkUpdateDescriptorSetWithTemplate(Marshaler& m);
    void impl_vkGetDescriptorSetLayoutSupport(Marshaler& m);
    void impl_vkCreateSampler(Marshaler& m);
    void impl_vkDestroySampler(Marshaler& m);
    void impl_vkCreateDebugReportCallbackEXT(Marshaler& m);
    void impl_vkDestroyDebugReportCallbackEXT(Marshaler& m);

    // -- Command pools and buffers --
    void impl_vkCreateCommandPool(Marshaler& m);
    void impl_vkDestroyCommandPool(Marshaler& m);
    void impl_vkResetCommandPool(Marshaler& m);
    void impl_vkAllocateCommandBuffers(Marshaler& m);
    void impl_vkFreeCommandBuffers(Marshaler& m);
    void impl_vkBeginCommandBuffer(Marshaler& m);
    void impl_vkEndCommandBuffer(Marshaler& m);
    void impl_vkResetCommandBuffer(Marshaler& m);
    void impl_vkCmdClearColorImage(Marshaler& m);
    void impl_vkCmdClearDepthStencilImage(Marshaler& m);
    void impl_vkCmdClearAttachments(Marshaler& m);
    void impl_vkCmdResolveImage(Marshaler& m);
    void impl_vkCmdBlitImage(Marshaler& m);
    void impl_vkGetPipelineCacheData(Marshaler& m);
    void impl_vkMergePipelineCaches(Marshaler& m);
    void impl_vkGetBufferDeviceAddress(Marshaler& m);
    void impl_vkGetBufferOpaqueCaptureAddress(Marshaler& m);
    void impl_vkGetDeviceMemoryOpaqueCaptureAddress(Marshaler& m);
    void impl_vkGetDeviceMemoryCommitment(Marshaler& m);
    void impl_vkTrimCommandPool(Marshaler& m);
    void impl_vkGetDeviceGroupPeerMemoryFeatures(Marshaler& m);
    void impl_vkCmdSetDeviceMask(Marshaler& m);
    void impl_vkQueueBindSparse(Marshaler& m);
    void impl_vkCreateSamplerYcbcrConversion(Marshaler& m);
    void impl_vkDestroySamplerYcbcrConversion(Marshaler& m);
    /// VkPhysicalDeviceProperties::pipelineCacheUUID (pipeline_cache.cpp).
    [[nodiscard]] static std::array<u8, 16> pipeline_cache_uuid();
    void impl_vkCmdExecuteCommands(Marshaler& m);
    /// The mip and layer counts a subresource range resolves against.
    struct ImageStateView {
        u32 mip_levels{1};
        u32 array_layers{1};
    };
    void impl_vkCmdUpdateBuffer(Marshaler& m);
    void impl_vkCmdFillBuffer(Marshaler& m);
    void impl_vkCmdCopyBuffer(Marshaler& m);
    void impl_vkCmdCopyBufferToImage(Marshaler& m);
    void impl_vkCmdCopyImage(Marshaler& m);
    void impl_vkCmdCopyImageToBuffer(Marshaler& m);
    void impl_vkCmdPipelineBarrier(Marshaler& m);
    void impl_vkCreateEvent(Marshaler& m);
    void impl_vkDestroyEvent(Marshaler& m);
    void impl_vkGetEventStatus(Marshaler& m);
    void impl_vkSetEvent(Marshaler& m);
    void impl_vkResetEvent(Marshaler& m);
    void impl_vkCmdSetEvent(Marshaler& m);
    void impl_vkCmdResetEvent(Marshaler& m);
    void impl_vkCmdWaitEvents(Marshaler& m);
    void impl_vkCreateQueryPool(Marshaler& m);
    void impl_vkDestroyQueryPool(Marshaler& m);
    void impl_vkGetQueryPoolResults(Marshaler& m);
    void impl_vkResetQueryPool(Marshaler& m);
    void impl_vkCmdResetQueryPool(Marshaler& m);
    void impl_vkCmdBeginQuery(Marshaler& m);
    void impl_vkCmdEndQuery(Marshaler& m);
    void impl_vkCmdWriteTimestamp(Marshaler& m);
    void impl_vkCmdCopyQueryPoolResults(Marshaler& m);
    /// VkQueryPipelineStatisticFlagBits of Vulkan 1.2 (bits 0..10); a
    /// pipeline-statistics query keeps one counter per bit, index = bit.
    static constexpr u32 kStatisticCounters = 11;
    static constexpr u32 kAllStatistics = (1u << kStatisticCounters) - 1;
    using StatisticValues = std::array<u64, kStatisticCounters>;
    /// A query's state as vkGetQueryPoolResults reports it: `value` for an
    /// occlusion or timestamp query, `statistics` (counter per bit) for a
    /// pipeline-statistics query of the pool's `mask`.
    struct QuerySlotView {
        bool available{false};
        u64 value{0};
        const StatisticValues* statistics{nullptr};
        u32 mask{0};
    };
    void impl_vkGetImageSubresourceLayout(Marshaler& m);
    void impl_vkGetBufferMemoryRequirements2(Marshaler& m);
    void impl_vkGetImageMemoryRequirements2(Marshaler& m);
    void impl_vkGetImageSparseMemoryRequirements2(Marshaler& m);
    void impl_vkGetImageSparseMemoryRequirements(Marshaler& m);
    void impl_vkBindBufferMemory2(Marshaler& m);
    void impl_vkBindImageMemory2(Marshaler& m);

    /// Test observability.
    [[nodiscard]] usize device_count() const noexcept {
        std::lock_guard lock(m_queue_mutex);
        return m_devices.size();
    }
    [[nodiscard]] usize command_buffer_count() const noexcept {
        return m_command_buffers.size();
    }
    [[nodiscard]] usize allocation_count() const noexcept {
        return m_allocations.size();
    }
    [[nodiscard]] usize buffer_count();
    [[nodiscard]] usize image_count();
    [[nodiscard]] usize image_view_count();
    [[nodiscard]] usize render_pass_count() const noexcept {
        return m_render_passes.size();
    }
    [[nodiscard]] usize shader_module_count() const noexcept {
        return m_shader_modules.size();
    }
    [[nodiscard]] usize pipeline_layout_count() const noexcept {
        return m_pipeline_layouts.size();
    }
    [[nodiscard]] usize pipeline_count() const noexcept {
        return m_pipelines.size();
    }
    [[nodiscard]] usize pipeline_cache_count() const noexcept {
        return m_pipeline_caches.size();
    }
    [[nodiscard]] usize framebuffer_count() const noexcept {
        return m_framebuffers.size();
    }

private:
public:
    // Descriptor data, shared with the layout builder in descriptors.cpp.
    struct DescriptorBindingLayout {
        u32 type, count, stages;
        /// First argument-buffer id of the binding (MslVulkanBinding::first);
        /// a combined image sampler's samplers start at sampler_first.
        u32 first{0};
        u32 sampler_first{0};
        /// The binding's first descriptor in its set's DescriptorSetState::descriptors.
        u32 descriptor_first{0};
        /// VkDescriptorSetLayoutBinding::pImmutableSamplers (empty: none).
        std::vector<u64> immutable_samplers;
        bool operator==(const DescriptorBindingLayout&) const = default;
    };
    using DescriptorBindings = std::map<u32, DescriptorBindingLayout>;
    /// VkDescriptorType values 0..10 (VK_DESCRIPTOR_TYPE_SAMPLER ..
    /// INPUT_ATTACHMENT): every type this device exposes.
    static constexpr u32 kDescriptorTypeCount = 11;
    /// 256 bytes of argument buffer, the least a table takes: fewer would
    /// save nothing, and give the pools more shapes to keep spares of.
    static constexpr u32 kTableSlotStep = 32;
    /// One descriptor (array element) of a set, as copies, dynamic offsets and
    /// traces look at it later. The type of its binding says which member of
    /// each pair it has.
    struct Descriptor {
        union {
            u64 buffer{0};
            u64 image_view;
            u64 buffer_view;
        };
        union {
            u64 offset{0};
            u64 sampler;
        };
        /// At most storage_descriptor_range().
        u32 range{0};
        bool written{false};
        bool whole_size{false};
    };
    static_assert(sizeof(Descriptor) == 24);
    /// One set layout, with what allocating, writing and binding its sets ask
    /// of it. Interned: identically defined set layouts share one object, so
    /// "identically defined" (spec "Pipeline Layout Compatibility") is pointer
    /// equality.
    struct SetLayout {
        DescriptorBindings bindings;
        /// Argument-buffer ids: every binding's runs, then the buffer-size slot.
        u32 slot_count{1};
        u32 buffer_size_slot{0};
        /// UNIFORM/STORAGE_BUFFER_DYNAMIC descriptors, in binding order.
        u32 dynamic_count{0};
        /// Every binding's descriptorCount summed, and per VkDescriptorType.
        u32 descriptor_count{0};
        std::array<u32, kDescriptorTypeCount> type_counts{};
        /// How many words its sets' argument buffers have: slot_count, then
        /// room for the buffer sizes and the descriptors, rounded up to a
        /// kTableSlotStep.
        u32 table_slots{1};
        /// Which other layouts' sets have the same memory (as many
        /// table_slots, written through by shaders or not).
        u32 shape{0};
        bool shader_writes{false};
        /// A number no other living layout has, as small as possible.
        u32 number{0};
        /// One of `bindings`, with what an update asks of it side by side.
        struct Binding {
            u32 number;
            u32 type, count, stages;
            u32 first, sampler_first, descriptor_first;
            const u64* immutable_samplers;  ///< `count` of them; null: none.
            const DescriptorBindingLayout* layout;
        };
        /// Where the buffer sizes start in a set's memory (DescriptorSetState::
        /// words), in bytes: one u32 per id, right after the words.
        [[nodiscard]] u64 sizes_offset() const { return u64{slot_count} * sizeof(u64); }
        /// Where its descriptors start.
        [[nodiscard]] u64 descriptors_offset() const {
            return (sizes_offset() + u64{slot_count} * sizeof(u32) + 7) & ~u64{7};
        }
        [[nodiscard]] u64 bytes() const { return descriptors_offset() + u64{descriptor_count} * sizeof(Descriptor); }
        /// `bindings` in ascending order of their numbers.
        std::vector<Binding> order;
        /// By binding number, one more than its index in `order`; 0: no such
        /// binding. Compilers of HLSL give each kind of register a range of
        /// numbers, so there are gaps, and a search in `order` was a sixth of
        /// what an update cost. Of numbers below kMostPlaces.
        std::vector<u32> places;
        static constexpr u32 kMostPlaces = 1024;
        /// What each slot of an immutable sampler holds in every set.
        struct ImmutableSampler {
            u32 slot;
            u64 word;  ///< SamplerState::word
            ::vitreo::graphics::BackendSamplerDesc desc;
        };
        std::vector<ImmutableSampler> immutable_samplers;

        [[nodiscard]] const Binding* find(u32 wanted) const {
            if (wanted < places.size()) return places[wanted] == 0 ? nullptr : &order[places[wanted] - 1];
            const auto at = std::ranges::lower_bound(order, wanted, {}, &Binding::number);
            return at != order.end() && at->number == wanted ? &*at : nullptr;
        }
        [[nodiscard]] const Binding* end() const { return order.data() + order.size(); }
    };
    using SharedSetLayout = std::shared_ptr<const SetLayout>;
    /// What an update says of one descriptor. The type of the update says
    /// which member of each pair it has.
    struct DescriptorInfo {
        union {
            u64 buffer{0};
            u64 image_view;
            u64 buffer_view;
        };
        union {
            u64 offset{0};
            u64 sampler;
        };
        union {
            u64 range{0};
            u64 image_layout;
        };
        /// The range is what VK_WHOLE_SIZE meant.
        bool whole_size{false};
    };
    /// The descriptors of one set, in memory of the set's. Those from `end()`
    /// on were not written since the set was allocated: what is there is not
    /// theirs, so allocating a set clears none of them.
    class DescriptorList {
    public:
        DescriptorList() = default;
        explicit DescriptorList(Descriptor* first) : m_first(first) {}
        [[nodiscard]] const Descriptor& operator[](usize index) const {
            static constexpr Descriptor kUnwritten{};
            return index < m_written ? m_first[index] : kUnwritten;
        }
        void put(u32 index, const Descriptor& value) {
            if (index >= m_written) {
                std::fill(m_first + m_written, m_first + index, Descriptor{});
                m_written = index + 1;
            }
            m_first[index] = value;
        }
        [[nodiscard]] const Descriptor* begin() const { return m_first; }
        [[nodiscard]] const Descriptor* end() const { return m_first + m_written; }

    private:
        Descriptor* m_first{nullptr};
        u32 m_written{0};
    };

private:
    static constexpr u64 kDescriptorBufferOffsetAlignment = 256;
    static constexpr u64 kMaxUniformDescriptorRange = 65536;
    /// The spec's minimum maxStorageBufferRange (2^27), reported only when
    /// the backend cannot say how large a buffer it binds.
    static constexpr u64 kMaxStorageDescriptorRange = 128u * 1024u * 1024u;
    /// maxStorageBufferRange as reported and enforced: the backend's largest
    /// buffer (MTLDevice.maxBufferLength), capped at 2^32 - 1 (the limit is a
    /// uint32_t, and each set's buffer-size array, which OpArrayLength and
    /// robust access read, holds 32-bit ranges).
    [[nodiscard]] u64 storage_descriptor_range() const { return m_storage_descriptor_range; }
    u64 m_storage_descriptor_range{kMaxStorageDescriptorRange};  ///< Of set_backend's device.

    /// A flag that is only ever set, by any thread at any time.
    struct StickyFlag {
        StickyFlag() = default;
        StickyFlag(const StickyFlag& other) noexcept : m_set(other.is_set()) {}
        StickyFlag& operator=(const StickyFlag& other) noexcept {
            m_set.store(other.is_set(), std::memory_order_relaxed);
            return *this;
        }
        [[nodiscard]] bool is_set() const noexcept { return m_set.load(std::memory_order_acquire); }
        void set() noexcept { m_set.store(true, std::memory_order_release); }

    private:
        std::atomic<bool> m_set{false};
    };
    /// What a descriptor update asks of the buffer, image view or sampler it
    /// names, and binding a vertex or index buffer of it, on one cache line
    /// and found without a lock or a search: every recording thread names
    /// thousands of them a frame. The object's handle is its handle here.
    struct alignas(64) ShaderResource : StableHandle {
        u64 device{0};
        /// What a slot naming it holds; to a buffer's, the offset is added.
        u64 word{0};
        /// The VkDescriptorTypes (bits) whose updates may name it and need no
        /// more than this record. The others go through validate_descriptor
        /// and encode_descriptor, which refuse the invalid ones. Beside them
        /// kBoundBuffer, kVertexBuffer and kIndexBuffer.
        u32 types{0};
        /// Of a buffer: a shader may find it without a command that names it
        /// (note_shader_visible).
        StickyFlag shader_visible;
        /// A buffer's size in bytes; of a `texture` its storage_generation
        /// when `word` was taken; of a buffer view its buffer's handle.
        u64 extent{0};
        /// Of a view whose texture the set's table must hold and name to draws
        /// (a render pass attachment: passes are ordered by who samples what
        /// they write; or memory always_resident does not cover), that texture
        /// and the view's native handle. Of a kBoundBuffer: its memory's
        /// buffer, and where it starts there. The texture, the view and the
        /// memory live while m_queue_mutex is held and the record has its
        /// handle.
        union {
            const ::vitreo::graphics::BackendTexture2D* texture{nullptr};
            const ::vitreo::graphics::BackendBuffer* heap;
        };
        union {
            const void* view{nullptr};
            u64 heap_offset;
        };
    };
    static_assert(sizeof(ShaderResource) == 64);
    /// ShaderResource::types: a buffer with memory, whose size is `extent`.
    static constexpr u32 kBoundBuffer = 1u << 31;
    /// Such a buffer that may be bound as a vertex buffer, or an index buffer.
    static constexpr u32 kVertexBuffer = 1u << 30, kIndexBuffer = 1u << 29;
    /// Handles below 2^32 for the first 255 owners of a place.
    using ShaderResources = StableHandleTable<ShaderResource, 24>;
    ShaderResources m_shader_resources;
    /// The record of the object that holds this, for the object's life.
    class ShaderResourceOwner {
    public:
        ShaderResourceOwner() = default;
        /// Empty when the table is full.
        ShaderResourceOwner(ShaderResources& table, u64 device) : m_table(&table), m_record(table.take()) {
            if (m_record == nullptr) return;
            *m_record = {};
            m_record->device = device;
            (void)ShaderResources::open(*m_record);
        }
        ShaderResourceOwner(ShaderResourceOwner&& other) noexcept
            : m_table(other.m_table), m_record(std::exchange(other.m_record, nullptr)) {}
        ShaderResourceOwner& operator=(ShaderResourceOwner&& other) noexcept {
            std::swap(m_table, other.m_table);
            std::swap(m_record, other.m_record);
            return *this;
        }
        ~ShaderResourceOwner() {
            if (m_record == nullptr) return;
            close();
            m_table->put_back(m_record);
        }
        /// From here on no update finds it.
        void close() const noexcept {
            if (m_record != nullptr) ShaderResources::close(*m_record);
        }
        [[nodiscard]] u64 handle() const noexcept { return m_record == nullptr ? 0 : m_record->handle(); }
        [[nodiscard]] ShaderResource* operator->() const noexcept { return m_record; }
        [[nodiscard]] ShaderResource& operator*() const noexcept { return *m_record; }

    private:
        ShaderResources* m_table{nullptr};
        ShaderResource* m_record{nullptr};
    };
    /// minTexelBufferOffsetAlignment: the spec's largest permitted value, which
    /// every Metal linear-texture alignment divides, so a view never needs an
    /// element bias.
    static constexpr u64 kTexelBufferOffsetAlignment = 256;
    /// maxTexelBufferElements (Metal texture buffers: 2^26 texels on Apple GPUs
    /// within maxBufferLength; the spec minimum is 65536).
    static constexpr u64 kMaxTexelBufferElements = 1u << 26;
    struct DescriptorSetLayoutState : StableHandle {
        u64 device{0};
        SharedSetLayout layout;
        u32 flags{0};
    };
    /// The buffer-size array of a descriptor set whose table does not give its
    /// words away: a slice of a block many sets share, which lives while any of
    /// its slices does.
    struct SizeSlice {
        std::shared_ptr<::vitreo::graphics::BackendHeap> block;
        u64 offset{0};
        [[nodiscard]] u32* host() const {
            auto* base = block ? static_cast<u8*>(block->host_pointer()) : nullptr;
            return base ? reinterpret_cast<u32*>(base + offset) : nullptr;
        }
    };
    struct ImageViewState;
    struct ImageState;
    struct DescriptorPoolState;
    /// Freed, a set waits with its table for the next allocation of its shape
    /// from any pool (m_spare_sets). An engine goes through thousands a frame
    /// and finds none of them in a cache, so what a set is made of is little and
    /// lies together: this, on one cache line, and the memory at `words`.
    struct alignas(128) DescriptorSetState : StableHandle {
        DescriptorPoolState* pool{nullptr};
        u64 device{0};
        /// Kept by the pool. Null while the set is free.
        const SetLayout* layout{nullptr};
        /// Counts the updates since the set was allocated.
        u64 generation{1};
        /// Submissions still running whose command buffers recorded this set
        /// (track_submission): a submitted set may not be written or freed.
        std::atomic<u32> pending_commands{0};
        [[nodiscard]] bool in_use() const { return pending_commands.load(std::memory_order_acquire) != 0; }
        /// Its place in DescriptorPoolState::live.
        u32 live_index{0};
        /// The table's words, when written in place (BackendDescriptorTable::
        /// words). The entries of the size array and the descriptors follow
        /// them, where the layout says (SetLayout::sizes_offset); without
        /// `words` they lie in `apart`.
        u64* words{nullptr};
        u32* size_entries{nullptr};
        /// Every binding's descriptors, at DescriptorBindingLayout::descriptor_first.
        DescriptorList descriptors;
        /// The GPU address of `words`.
        u64 address{0};
        /// Whether a slot may name a texture the table holds.
        bool names_textures{false};
        /// An ImageState::linear_shadow image was written to it: only such a
        /// set is searched for them at submission (linear_shadow_copies).
        bool linear_shadow{false};
        /// Named by the vkFreeDescriptorSets that is running.
        bool being_freed{false};
        /// The set's argument buffer (shared backend descriptor table). Its
        /// last slot points at the buffer-size array (one u32 per id).
        std::unique_ptr<::vitreo::graphics::BackendDescriptorTable> table;
        struct Apart {
            SizeSlice sizes;
            u32 slot_count{1};
            std::vector<Descriptor> descriptors;
        };
        std::unique_ptr<Apart> apart;
    };
    static_assert(sizeof(DescriptorSetState) == 128);
    /// Externally synchronized by the app, with every set allocated from it
    /// (vkAllocateDescriptorSets, "Host Synchronization"): allocating,
    /// freeing and resetting take no lock.
    struct DescriptorPoolState : StableHandle {
        u64 device{0};
        u32 flags{0}, max_sets{0};
        /// Per VkDescriptorType.
        std::array<u32, kDescriptorTypeCount> capacity{}, remaining{};
        std::vector<DescriptorSetState*> live;
        /// Freed sets by SetLayout::shape, still with their tables: the next
        /// allocation of that shape takes one instead of building it. By
        /// shape, not by layout: an engine has hundreds of layouts and few
        /// sizes. Only what one batch from m_spare_sets left over, or what
        /// was freed since hand_on_spares.
        std::vector<std::vector<DescriptorSetState*>> spares;
        usize spare_count{0};
        /// The layouts of its live sets, by SetLayout::number. Kept until the
        /// pool is empty and a layout has been destroyed since (`layouts_seen`,
        /// m_layouts_destroyed): counting each set would have every thread
        /// write to the few layouts they all use.
        std::vector<SharedSetLayout> layouts;
        u64 layouts_seen{0};
        /// Buffer-size slices of sets it no longer has, by size
        /// (size_slice_bytes).
        std::unordered_map<u64, std::vector<SizeSlice>> spare_sizes;
    };
    struct BufferViewState {
        u64 device{0};
        u64 buffer{0};
        u32 format{0};
        u64 offset{0};
        u64 range{0};
        std::shared_ptr<::vitreo::graphics::BackendTextureBuffer> view;
        ShaderResourceOwner record{};  ///< Its handle, and what updates need.
    };
    struct UpdateTemplateEntry {
        /// Its binding in the template's layout.
        const SetLayout::Binding* binding;
        u32 array_element, count, type;
        usize offset, stride;
    };
    struct UpdateTemplateState : StableHandle {
        u64 device{0};
        SharedSetLayout layout;
        std::vector<UpdateTemplateEntry> entries;
        /// The bytes of pData the entries read: [data_begin, data_end).
        usize data_begin{0}, data_end{0};
    };
    LayeredHandleTable<BufferViewState> m_buffer_views;
    StableHandleTable<UpdateTemplateState> m_update_templates;
    /// Encodes one descriptor into its set's table (and buffer-size array).
    [[nodiscard]] bool encode_descriptor(DescriptorSetState& set, const DescriptorBindingLayout& binding,
                                         u32 element, const Descriptor& value);
    /// Empties one descriptor's slots (an unwritten descriptor copied in).
    void clear_descriptor(DescriptorSetState& set, const DescriptorBindingLayout& binding, u32 element);
    /// One update: `count` descriptors from element `array` of a binding of the
    /// set's layout on. Each reads the info `stride` bytes after the last one's;
    /// without `infos` none is read (samplers that are all immutable). All of it
    /// is guest memory that another thread may be writing: read once.
    struct DescriptorWrite {
        const SetLayout::Binding* binding;
        u32 array, count, type;
        const Byte* infos;
        usize stride;
    };
    /// Writes descriptors of one kind by the records of what they name.
    enum class DescriptorKind : u8;
    enum class WriteResult : u8;
    template <bool Wide, DescriptorKind Kind>
    class DescriptorWriter;
    /// Whether the buffer of a buffer view is there, with its memory.
    [[nodiscard]] bool has_buffer(const BufferViewState& view) const;
    /// Validates one written descriptor against its type and the device's objects.
    [[nodiscard]] bool validate_descriptor(u64 device, u32 type, DescriptorInfo& value);
    /// False, and nothing written, when a descriptor is invalid. `lock` is of
    /// StateMutex::objects, and taken when something needs it.
    template <bool Wide>
    [[nodiscard]] bool write_descriptors(DescriptorSetState& set, const DescriptorWrite& write,
                                         std::shared_lock<StripedRwLock>& lock);
    /// The same through validate_descriptor and encode_descriptor.
    template <bool Wide>
    [[nodiscard]] bool encode_descriptors(DescriptorSetState& set, const DescriptorWrite& write);
    /// VkCopyDescriptorSet: `values` as they are in the source set.
    [[nodiscard]] bool copy_descriptors(DescriptorSetState& set, u32 binding, u32 array, u32 type,
                                        std::span<const Descriptor> values);
    /// The writes and copies of vkUpdateDescriptorSets, for a guest of the
    /// given pointer width.
    class GuestPages;
    template <bool Wide>
    void apply_descriptor_writes(Marshaler& m, u64 device, const Byte* writes, u32 count, GuestPages& pages,
                                 std::shared_lock<StripedRwLock>& lock);
    template <bool Wide>
    void apply_descriptor_copies(Marshaler& m, u64 device, const Byte* copies, u32 count);
    /// How a shader reads a 2D view of `image`; nullopt for a view type a
    /// 2D image cannot have.
    [[nodiscard]] static std::optional<::vitreo::graphics::BackendTextureViewDesc> shader_view_desc(
        const ImageViewState& view, const ImageState& image);
    StableHandleTable<DescriptorSetLayoutState> m_descriptor_layouts;
    StableHandleTable<DescriptorPoolState> m_descriptor_pools;
    StableHandleTable<DescriptorSetState> m_descriptor_sets;
    /// Buffer-size slices no descriptor pool holds, by size, for sets that do
    /// not have their sizes beside their words (DescriptorSetState::apart). A set
    /// needs a few hundred bytes; a heap of its own was a page zeroed (and, under
    /// memory pressure, faulted back in) per vkAllocateDescriptorSets. A set is freed
    /// (vkFreeDescriptorSets, vkResetDescriptorPool, vkDestroyDescriptorPool)
    /// only when no pending command buffer uses it, and the command buffers
    /// that recorded it are invalid from then on.
    std::unordered_map<u64, std::vector<SizeSlice>> m_spare_size_slices;
    static constexpr usize kSpareSizeSlicesPerSize = 65536;
    static constexpr u64 kSizeBlockBytes = 256 * 1024;
    /// Guards m_spare_size_slices. The innermost lock.
    SpinRwLock m_spare_heaps_mutex;
    /// The bytes of a set's slice (the spare key): a power of two, so every
    /// slice keeps the 256-byte alignment of a constant address.
    [[nodiscard]] static constexpr u64 size_slice_bytes(u32 slot_count) noexcept {
        return std::bit_ceil(std::max<u64>(256, u64{slot_count} * sizeof(u32)));
    }
    /// A slice for `slot_count` sizes, its contents undefined; empty when
    /// out of memory.
    [[nodiscard]] SizeSlice take_size_slice(DescriptorPoolState& pool, u32 slot_count);
    /// Slices a pool takes from the shared ones at a time.
    static constexpr usize kSizeSliceBatch = 64;
    /// Freed sets no pool holds, by SetLayout::shape, the last freed in use
    /// first. When every pool kept its own, an engine with a pool per thread
    /// and frame went round 300,000 sets to use a few thousand at a time, and
    /// under memory pressure each came back from the compressor.
    std::vector<std::vector<DescriptorSetState*>> m_spare_sets;
    usize m_spare_set_count{0};
    /// Guards the two. Innermost.
    SpinRwLock m_spare_sets_mutex;
    static constexpr usize kSpareSets = 65536;
    static constexpr usize kSpareSetBatch = 32;
    /// The sets of a pool that nobody will take from it soon go to
    /// m_spare_sets.
    void hand_on_spares(DescriptorPoolState& pool);
    /// A set of @p layout without a handle, as vkAllocateDescriptorSets returns
    /// one: a spare one, or a new one. Null when out of memory.
    [[nodiscard]] DescriptorSetState* take_set(DescriptorPoolState& pool, const SharedSetLayout& layout);
    [[nodiscard]] DescriptorSetState* build_set(DescriptorPoolState& pool, const SetLayout& layout);
    /// Every slot empty but those of the immutable samplers.
    [[nodiscard]] static bool empty_set(DescriptorSetState& set, const SetLayout& layout);
    /// Keeps a set that is no longer live for the pool's next allocation. Lets
    /// go of the textures its table held.
    static void shelve_set(DescriptorPoolState& pool, DescriptorSetState& set);
    /// Destroys a set that is no longer live.
    void discard_set(DescriptorPoolState& pool, DescriptorSetState& set);
    /// Destroys a pool with every set it has.
    void discard_pool(DescriptorPoolState& pool);
    /// The pool is empty: lets go of the layouts, if one may be the last use.
    void forget_layouts(DescriptorPoolState& pool);
    /// A pool being destroyed leaves its slices to the others.
    void release_size_slices(DescriptorPoolState& pool);
    /// vkAllocateDescriptorSets for a guest of the given pointer width.
    template <bool Wide>
    [[nodiscard]] u32 allocate_descriptor_sets(Marshaler& m, u64 device, GuestAddr info, GuestAddr output);
    void destroy_descriptor_layout(DescriptorSetLayoutState& layout);
    void destroy_update_template(UpdateTemplateState& state);
    template <bool Wide>
    void apply_update_template(Marshaler& m, DescriptorSetState& set, const UpdateTemplateState& update,
                               GuestAddr data);
    /// The interned SetLayout of `bindings`, by content hash.
    [[nodiscard]] SharedSetLayout intern_layout(DescriptorBindings&& bindings);
    /// Guards the interned layouts and their numbers.
    std::mutex m_layouts_mutex;
    std::unordered_map<u64, std::vector<std::weak_ptr<const SetLayout>>> m_interned_layouts;
    /// SetLayout::shape by slot count and shader_writes.
    std::unordered_map<u64, u32> m_layout_shapes;
    /// SetLayout::number. Shared with the layouts, which give theirs back.
    struct LayoutNumbers {
        std::mutex mutex;
        std::vector<u32> free;
        u32 next{0};
    };
    std::shared_ptr<LayoutNumbers> m_layout_numbers{std::make_shared<LayoutNumbers>()};
    std::atomic<u64> m_layouts_destroyed{0};
    /// Vulkan defines a command buffer lifecycle and rejects out-of-order
    /// transitions. Tracking it is what turns "record twice without ending"
    /// from silent corruption into VK_ERROR_VALIDATION-shaped refusal.
    enum class CommandBufferState { Initial, Recording, Executable, Pending, Invalid };

    struct DeviceState {
        u64 physical_device{0};
        u64 queue_handle{0};
        /// The dispatch key of the device, its queue and command buffers.
        GuestAddr dispatch{0};
        /// Created through a layer chain: the trampoline owns the guest
        /// objects and gives new queues/command buffers their dispatch key.
        bool layered{false};
        bool lost{false};
        bool swapchain_enabled{false};
        bool full_screen_enabled{false};
        bool requirements2_enabled{false};
        bool bind_memory2_enabled{false};
        /// robustBufferAccess was enabled: guest shaders are index-clamped.
        bool robust_buffer_access{false};
        /// VkPhysicalDeviceFeatures the device was created with, as pipeline
        /// creation validates against them.
        bool independent_blend{false}, dual_src_blend{false}, logic_op{false};
        bool depth_clamp{false}, depth_bias_clamp{false}, fill_mode_non_solid{false}, wide_lines{false};
        bool depth_bounds{false}, multi_viewport{false}, sample_rate_shading{false}, alpha_to_one{false};
        bool multi_draw_indirect{false}, draw_indirect_count{false};
        bool separate_depth_stencil_layouts{false}, host_query_reset{false}, occlusion_query_precise{false};
        /// geometryShader enabled: pipelines may have a geometry stage, and
        /// the adjacency topologies are valid (VUID-VkPipelineInputAssembly
        /// StateCreateInfo-topology-00429).
        bool geometry_shader{false};
        /// tessellationShader enabled: pipelines may have the two
        /// tessellation stages, and patch lists are valid (-00430).
        bool tessellation_shader{false};
        bool pipeline_statistics_query{false};
        bool timeline_semaphore{false}, buffer_device_address{false}, imageless_framebuffer{false};
        bool multiview{false};
        /// Promoted extensions the device was created with (their command
        /// aliases resolve only then).
        std::vector<std::string> extensions;
    };
    struct FenceState {
        u64 device;
        bool signaled;
        bool pending{false};
    };
    [[nodiscard]] bool has_device(u64 device) const;
    [[nodiscard]] std::vector<u64> read_fences(Marshaler& m);

    struct CommandPoolState {
        u64 device{0};
        u32 queue_family{0};
    };

public:
    /// Tests only: the buffer-size heap of descriptor set @p set (nullptr if
    /// there is no such set).
    [[nodiscard]] const void* descriptor_size_heap_for_test(u64 set);
    [[nodiscard]] const ::vitreo::graphics::BackendDescriptorTable* descriptor_table_for_test(u64 set);
    /// Whether every queued operation reaches the backend within `limit`.
    [[nodiscard]] bool queue_submitted_for_test(std::chrono::milliseconds limit);
    /// While held, no submission's completion reaches the host.
    void hold_retiring_for_test(bool hold);
    /// Holds the queue's state as the queue threads do while they change it.
    [[nodiscard]] auto hold_queue_for_test() { return QueueLock(m_queue_mutex.queue); }
    /// How often the GPU was made to wait for the host's query results.
    [[nodiscard]] u64 query_result_stops_for_test();
    /// maxComputeWorkGroupSize / maxComputeWorkGroupInvocations as reported.
    /// Metal: 1,024 threads per threadgroup on Apple GPUs.
    static constexpr std::array<u32, 3> kComputeGroupSize{1024, 1024, 64};
    static constexpr u32 kComputeGroupInvocations = 1024;
private:
    /// maxPushConstantsSize (spec minimum 128). The block binds with
    /// setBytes (Metal allows 4 KiB); the dispatch-base and view-index words
    /// the translator adds sit past it (spirv_dispatch_base.hpp).
    static constexpr u32 max_push_constants = 256;
    struct PushConstantRange {
        u32 offset{0};
        u32 size{0};
        u32 stages{0};
        bool operator==(const PushConstantRange&) const = default;
    };
    /// maxBoundDescriptorSets: every set an argument buffer
    /// (MSL_VULKAN_DESCRIPTOR_SET_COUNT) bound at its own table index
    /// (backend_bindings.hpp, the Vulkan index map).
    static constexpr u32 max_bound_descriptor_sets = ::vitreo::graphics::BACKEND_VULKAN_MAX_DESCRIPTOR_SETS;
    static_assert(max_bound_descriptor_sets <= ::vitreo::graphics::MSL_VULKAN_DESCRIPTOR_SET_COUNT);
    /// The push-constant ranges and the first set layouts of a pipeline
    /// layout. Interned: "compatible for set N" (spec "Pipeline Layout
    /// Compatibility": identical ranges, and identically defined set layouts
    /// for sets 0 to N) is pointer equality of two layouts' prefixes of N + 1
    /// sets.
    struct LayoutPrefix {
        std::shared_ptr<const LayoutPrefix> shorter;  ///< Null: this has the ranges, and no set.
        SharedSetLayout set;                          ///< The last.
    };
    struct PipelineLayoutState {
        u64 device{0};
        /// The union of the ranges that include VK_SHADER_STAGE_COMPUTE_BIT.
        PushConstantRange compute_push;
        std::vector<PushConstantRange> push_ranges;
        std::vector<SharedSetLayout> sets;
        /// With sets 0 to n: null past the last set.
        std::array<std::shared_ptr<const LayoutPrefix>, max_bound_descriptor_sets> prefixes;
    };
    /// Fills in `layout.prefixes`. With m_queue_mutex held exclusively.
    void intern_prefixes(PipelineLayoutState& layout);
    /// The translator options every pipeline over `layout` compiles with:
    /// each set as an argument buffer at its table's Metal index, the dynamic
    /// buffers in vkCmdBindDescriptorSets offset order, push constants at 0.
    [[nodiscard]] static ::vitreo::graphics::MslCompileOptions msl_options(const PipelineLayoutState& layout);

    struct BoundDescriptorSet {
        DescriptorSetState* set{nullptr};
        u64 handle{0};
        /// Of the pipeline layout it was bound with, up to it; null: no set.
        std::shared_ptr<const LayoutPrefix> prefix;
        /// pDynamicOffsets of the set's dynamic descriptors, in binding then
        /// element order (the order vkCmdBindDescriptorSets consumes them).
        std::vector<u32> dynamic_offsets;
        /// The set's generation when the command buffer first recorded it
        /// (RecordedSets): a draw finds it here without a lookup.
        u64 generation{0};
        /// Binds nothing. The next set's offsets take the memory of the last's.
        void clear() {
            set = nullptr;
            handle = 0;
            prefix.reset();
            dynamic_offsets.clear();
            generation = 0;
        }
    };

    /// Pipeline state a graphics pipeline fixes, and which of it is dynamic
    /// (pipelines.cpp; the draw commands combine it with the command
    /// buffer's dynamic state).
    static constexpr u32 kMaxViewports = 16;
    static constexpr u32 kMaxVertexBindings = 32;
    /// The descriptor set of pass C's records table (geometry.cpp): pass C
    /// is generated and declares no other resource.
    static constexpr u32 kGeometryPassCSet = 7;
    /// Pass B's table: these bindings in slots 0-5, the size slot after.
    static constexpr std::array<u32, 6> kGeometryKernelBindings{
        ::vitreo::graphics::kGsBindingRecordsIn,  ::vitreo::graphics::kGsBindingParams,
        ::vitreo::graphics::kGsBindingAssembly,   ::vitreo::graphics::kGsBindingRecordsOut,
        ::vitreo::graphics::kGsBindingIndicesOut, ::vitreo::graphics::kGsBindingStatistics};
    /// The shaders of a tessellated draw share one table: the stage
    /// buffers' bindings (kGsBinding*, kTessBinding*) from RecordsIn on, a
    /// slot each, the size slot, then the vertex kernel's pull params and
    /// pulled bindings. The geometry shader after it has a second one, of
    /// the first kStageTableSize + 1 slots.
    static constexpr u32 kStageTableFirst = ::vitreo::graphics::kGsBindingRecordsIn;
    static constexpr u32 kStageTableSize = ::vitreo::graphics::kTessBindingPoints - kStageTableFirst + 1;
    static constexpr u32 kStageTablePullParams = kStageTableSize + 1;
    static constexpr u32 kStageTablePulls = kStageTablePullParams + 1;
    /// Pass A's table: the pulled bindings, the pull params, these, the
    /// size slot.
    static constexpr std::array<u32, 4> kCaptureKernelBindings{
        ::vitreo::graphics::kGsBindingRecordsIn, ::vitreo::graphics::kGsBindingParams,
        ::vitreo::graphics::kGsBindingAssembly, ::vitreo::graphics::kGsBindingIndexData};
    static constexpr u32 kMaxVertexAttributes = 32;
    /// maxTessellationPatchSize.
    static constexpr u32 kMaxPatchControlPoints = 32;
    struct StencilFace {
        ::vitreo::graphics::BackendStencilFaceDesc ops;
        u32 compare_mask{0xFF}, write_mask{0xFF}, reference{0};
    };
    struct GraphicsPipelineState {
        std::unique_ptr<::vitreo::graphics::BackendPipeline> pipeline;
        /// Vertex bindings the vertex shader pulls, in pull-table id order
        /// (the params words follow at id pull_bindings.size()).
        std::vector<::vitreo::graphics::VertexPullBindingUse> pull_bindings;
        u32 vk_topology{0};
        ::vitreo::graphics::BackendPrimitiveTopology topology{::vitreo::graphics::BackendPrimitiveTopology::TriangleList};
        bool primitive_restart{false};
        /// Bit n: VkDynamicState n (core 0..8) is dynamic.
        u32 dynamic_states{0};
        bool rasterizer_discard{false};
        ::vitreo::graphics::BackendCullMode cull{::vitreo::graphics::BackendCullMode::None};
        bool cull_both{false};
        ::vitreo::graphics::BackendFillMode fill{::vitreo::graphics::BackendFillMode::Fill};
        bool front_counter_clockwise{true};
        bool depth_clamp{false};
        bool depth_bias{false};
        float depth_bias_constant{0}, depth_bias_clamp{0}, depth_bias_slope{0};
        float line_width{1.0f};
        bool depth_test{false}, depth_write{false};
        ::vitreo::graphics::BackendCompare depth_compare{::vitreo::graphics::BackendCompare::Never};
        bool depth_bounds_test{false};
        float min_depth_bounds{0}, max_depth_bounds{1};
        bool stencil_test{false};
        StencilFace front, back;
        std::array<float, 4> blend_constants{};
        u32 viewport_count{1};
        std::array<std::array<float, 6>, kMaxViewports> viewports{};
        std::array<std::array<i32, 4>, kMaxViewports> scissors{};
        u32 samples{1};
        u64 render_pass{0};
        u32 subpass{0};
        bool vertex_push{false}, fragment_push{false};
        /// The subpass has a depth/stencil attachment (depth-stencil state applies).
        bool has_depth_stencil{false};
        /// Multiview subpass: the draw runs once per view, its index at
        /// push-constant byte max_push_constants (spirv apply_view_index).
        u32 view_mask{0};
        /// VK_PIPELINE_CREATE_VIEW_INDEX_FROM_DEVICE_INDEX_BIT: ViewIndex
        /// reads DeviceIndex, 0 on this one-device group, in every view.
        bool view_index_from_device{false};
        /// What a fragment-invocation counting variant of this pipeline is
        /// built from (statistics.cpp), kept for a pipeline with a guest
        /// fragment shader that rasterizes; null otherwise.
        struct StatisticsSource {
            ::vitreo::graphics::BackendPipelineDesc desc;
            std::vector<u32> fragment_words;
            ::vitreo::graphics::MslCompileOptions fragment_options;
            std::string fragment_entry;
        };
        std::shared_ptr<StatisticsSource> statistics_source;
        /// A pipeline with a geometry stage (geometry.cpp): `pipeline` is
        /// pass C (the geometry shader's outputs drawn with the fragment
        /// shader); these are passes A and B.
        struct GeometryState {
            std::unique_ptr<::vitreo::graphics::BackendComputePipeline> vertex_kernel;
            std::unique_ptr<::vitreo::graphics::BackendComputePipeline> geometry_kernel;
            ::vitreo::graphics::GeometryStageInfo info;
            ::vitreo::graphics::GeometryRecordLayout records;
            /// Vertex bindings pass A pulls, in its table's order.
            std::vector<::vitreo::graphics::VertexPullBindingUse> pull_bindings;
            bool vertex_push{false}, geometry_push{false};
        };
        std::unique_ptr<GeometryState> geometry;
        /// A pipeline with tessellation stages (tessellation.cpp): the
        /// vertex and control shaders as kernels, and the evaluation shader
        /// as `pipeline`'s vertex function, or as a kernel before a geometry
        /// shader (`geometry` then has only passes B and C).
        struct TessellationState {
            ::vitreo::graphics::TessellationLayout layout;
            std::unique_ptr<::vitreo::graphics::BackendComputePipeline> vertex_kernel;
            std::unique_ptr<::vitreo::graphics::BackendComputePipeline> control_kernel;
            std::unique_ptr<::vitreo::graphics::BackendComputePipeline> evaluation_kernel;
            /// Vertex bindings the vertex kernel pulls: the slots after
            /// kStageTablePulls, in order.
            std::vector<::vitreo::graphics::VertexPullBindingUse> pull_bindings;
            bool vertex_push{false}, control_push{false}, evaluation_push{false};
            /// One past the evaluation shader's highest output Location.
            u32 output_locations{0};
            /// VITREO_VULKAN_DIAG has named its first draw.
            std::atomic<bool> named{false};
        };
        std::unique_ptr<TessellationState> tessellation;
        /// VkPipelineTessellationStateCreateInfo::patchControlPoints; 0
        /// without tessellation stages.
        u32 patch_control_points{0};
        /// depthBoundsTestEnable over a depth aspect: the fragment shader
        /// tests the bounds itself (graphics::apply_depth_bounds_fragment)
        /// with the depth attachment (its copy, for a draw that writes depth)
        /// and the bounds in this descriptor set's table (bind_depth_bounds); ~0u otherwise.
        u32 depth_bounds_set{~0u};
        /// An adjacency topology without a geometry stage: the draw
        /// rasterizes each primitive's main vertices (spec "Line / Triangle
        /// Lists and Strips With Adjacency": the others are only accessible
        /// in a geometry shader), assembled on the GPU into a list.
        bool adjacency_list{false};
        /// The counting variant, built at the first draw that needs it.
        std::unique_ptr<::vitreo::graphics::BackendPipeline> statistics_pipeline;
        bool statistics_failed{false};
    };
    struct BufferState;
    struct VertexBinding {
        u64 buffer{0};
        u64 offset{0};
        bool operator==(const VertexBinding&) const = default;
    };
    /// Where the bytes of a bound buffer are, from an offset on.
    struct BufferPlace {
        VertexBinding of;    ///< the buffer and offset it was found for
        u64 epoch{0};        ///< m_object_epoch then; another one: find it again
        const ::vitreo::graphics::BackendBuffer* heap{nullptr};
        u64 heap_offset{0};
        u64 address{0};      ///< for the GPU; 0: the heap has none
        u64 bytes{0};        ///< to the buffer's end
    };
    /// Notes where @p binding of @p buffer is; false when it has no memory.
    bool take_place(const BufferState& buffer, const VertexBinding& binding, BufferPlace& place) const;
    /// Whether @p device may bind @p binding as the @p kind of buffer
    /// (kVertexBuffer, kIndexBuffer) it is meant for. Then @p place is where
    /// it is, if it has memory.
    [[nodiscard]] bool place_binding(u64 device, const VertexBinding& binding, u32 kind, BufferPlace& place) const;
    /// @p place, for @p binding; null when the buffer or its memory is gone.
    [[nodiscard]] const BufferPlace* locate(const VertexBinding& binding, BufferPlace& place) const;
    /// Dynamic state values set with vkCmdSet* (used where the bound
    /// pipeline declares that state dynamic).
    struct DynamicValues {
        std::array<std::array<float, 6>, kMaxViewports> viewports{};
        std::array<std::array<i32, 4>, kMaxViewports> scissors{};
        float line_width{1.0f};
        float depth_bias_constant{0}, depth_bias_clamp{0}, depth_bias_slope{0};
        std::array<float, 4> blend_constants{};
        float min_depth_bounds{0}, max_depth_bounds{1};
        u32 front_compare{0}, back_compare{0}, front_write{0}, back_write{0}, front_reference{0}, back_reference{0};
        /// Bit n: VkDynamicState n has been set in this command buffer.
        u32 set{0};
        /// Viewports / scissors set so far (bit per index).
        u32 viewports_set{0}, scissors_set{0};
    };

    /// The render pass instance a command buffer is inside.
    struct ActivePass {
        u64 pass{0};
        u64 framebuffer{0};
        u32 subpass{0};
        i32 x{0}, y{0};
        u32 width{0}, height{0};
        /// VkClearValue of every attachment (16 bytes: float/int/uint colour,
        /// or depth float + stencil uint).
        std::vector<std::array<u32, 4>> clear_values;
        bool secondary_contents{false};
        /// The attachments' image views (the framebuffer's, or for an
        /// imageless framebuffer the ones vkCmdBeginRenderPass named).
        std::vector<u64> views;
        /// Attachments of the current subpass whose contents are still
        /// undefined (note_undefined_contents): bit i for color attachment i
        /// of the subpass, and the depth and stencil planes. The first draw
        /// takes them, and an attachment clear before it ends them.
        struct Undefined {
            u8 colors{0};
            bool depth{false}, stencil{false};
            [[nodiscard]] bool any() const noexcept { return colors != 0 || depth || stencil; }
        } undefined;
    };

    /// What one pipeline-statistics query counted, folded together when the
    /// submission retires: counts the recording knew, readers of GPU-supplied
    /// counts copied at execution (indirect arguments, index data), and the
    /// fragment shaders' {low, high} invocation words.
    struct StatisticsTally {
        StatisticValues counted{};
        std::vector<std::function<void(StatisticValues&)>> at_retire;
        std::shared_ptr<::vitreo::graphics::BackendHeap> fragment_record;
        /// Geometry-shader {invocations, primitives, clipped primitives}
        /// pass B adds (geometry draws), zeroed where the query begins.
        std::shared_ptr<::vitreo::graphics::BackendHeap> geometry_record;
        /// What tessellated draws add, a geometry shader's after them too:
        /// address, 0 before the first of them (tessellation_record).
        u64 tessellation_record{0};
    };
    /// What one draw leaves for the next (draws.cpp).
    struct DrawState;
    /// Compute that runs where the subpass being recorded begins, and its
    /// memory (tessellation.cpp).
    struct HoistedCompute;
    /// Its steps: every dispatch of one may overlap the others of the step,
    /// and is done before the next step starts.
    enum class HoistStep : u8 {
        Fill,         ///< counters
        Count,        ///< the commands an indirect-count draw may use
        Resolve,      ///< an indirect command's buffers and arguments
        Vertex,
        Control,
        CountPoints,  ///< the compute tessellator
        Place,
        WritePoints,
        Evaluate,
        Geometry,
    };
    static constexpr usize kHoistSteps = 10;
    /// What a command changed that DrawState was made from.
    enum DrawChange : u32 {
        kSubpassChange = 1u << 0,
        kPipelineChange = 1u << 1,
        kDynamicChange = 1u << 2,  ///< vkCmdSet*
        kSetsChange = 1u << 3,     ///< descriptor sets and dynamic offsets
        kVertexChange = 1u << 4,   ///< vertex buffers
        kEveryDrawChange = ~0u,
    };
    /// What a recording names. Its submissions hold it too (QueueWork), so
    /// what they walk stays as it was submitted, whatever becomes of the
    /// command buffer meanwhile.
    struct Recording {
        struct ImageUse {
            u64 image;
            u32 before;
            u32 after;
            bool discard{false};
            u32 mip{0};
            u32 layer{0};
        };
        std::vector<ImageUse> images;
        /// A buffer the GPU reads or writes for a command that names it, and
        /// which of its bytes.
        struct BufferUse {
            u64 buffer;
            u64 begin{0};
            u64 end{std::numeric_limits<u64>::max()};
        };
        std::vector<BufferUse> buffers;
        /// Buffers named by commands that have no GPU access of their own:
        /// barriers, and vkCmdCopyQueryPoolResults (the host writes).
        std::vector<u64> named_buffers;
        std::vector<u64> pipelines;
        RecordedSets<DescriptorSetState> sets;

        /// Buffers and pipelines a draw or bind names again and again.
        void use_buffer(u64 handle) {
            if (!recent_buffers.seen(handle)) buffers.push_back({handle});
        }
        /// From here on use_buffer notes every buffer again.
        void forget_buffers() { recent_buffers = {}; }
        void use_pipeline(u64 handle) {
            if (!recent_pipelines.seen(handle) && std::ranges::find(pipelines, handle) == pipelines.end()) {
                pipelines.push_back(handle);
            }
        }
        void clear() {
            images.clear();
            buffers.clear();
            named_buffers.clear();
            pipelines.clear();
            sets.clear();
            recent_buffers = {};
            recent_pipelines = {};
        }

    private:
        /// Notes handles; one it has seen may be forgotten.
        struct RecentHandles {
            std::array<u64, 64> handles{};
            [[nodiscard]] bool seen(u64 handle) {
                return std::exchange(handles[handle % handles.size()], handle) == handle;
            }
        };
        RecentHandles recent_buffers, recent_pipelines;
    };
    /// A buffer that is the destination of query-result copies, as GPU
    /// addresses, for as long as a copy into it may be recorded or run.
    struct ResultBuffer {
        u64 buffer{0};
        u64 begin{0}, end{0};
        /// A shader or an image may reach these bytes without a command that
        /// names the buffer: through a descriptor, a device address or memory
        /// they share.
        StickyFlag reachable;
    };
    /// What one vkCmdCopyQueryPoolResults writes, as GPU addresses.
    struct ResultCopy {
        std::shared_ptr<const ResultBuffer> into;
        u64 begin{0}, end{0};
        /// Recorded in a command buffer that may run again before this copy is
        /// done (SIMULTANEOUS_USE), and then counts its queries anew.
        bool replayed{false};
    };
    struct CommandBufferState_ {
        u64 pool{0};
        u64 device{0};
        /// The queue threads move it on from Pending, while a program at fault
        /// may be recording into the pending command buffer.
        Relaxed<CommandBufferState> state{CommandBufferState::Initial};
        u32 usage{0};
        RecordingFailure recording_failed;
        std::shared_ptr<::vitreo::graphics::BackendCommandList> list;
        using ImageUse = Recording::ImageUse;
        std::shared_ptr<Recording> recording{std::make_shared<Recording>()};
        bool active_pass{false};
        ImageUse pass_final_layout{};
        ActivePass pass;
        std::shared_ptr<DrawState> drawing;
        u32 draw_changes{kEveryDrawChange};
        std::shared_ptr<HoistedCompute> hoisted;
        /// `list`'s operations before the subpass being recorded.
        usize subpass_start{0};
        /// That subpass waits for events (vkCmdWaitEvents).
        bool subpass_waits{false};
        u64 compute_pipeline{0};
        u64 graphics_pipeline{0};
        std::array<VertexBinding, kMaxVertexBindings> vertex_bindings{};
        u32 vertex_bindings_set{0};
        u64 index_buffer{0};
        u64 index_offset{0};
        u32 index_type{0};
        /// Of the vertex bindings and the index buffer.
        std::array<BufferPlace, kMaxVertexBindings> vertex_places{};
        BufferPlace index_place;
        DynamicValues dynamic;
        /// Per-recording GPU-visible scratch (vertex-pull tables, dynamic
        /// offsets, generated indices and indirect arguments): blocks live
        /// until the command buffer is reset or begun again.
        std::vector<std::shared_ptr<::vitreo::graphics::BackendHeap>> upload_blocks;
        usize upload_used{0};
        /// The last block's address and bytes, once upload() took from it.
        u64 upload_address{0};
        u8* upload_host{nullptr};
        /// The last block had another recording's bytes in it.
        bool upload_block_reused{false};
        /// VK_COMMAND_BUFFER_LEVEL_SECONDARY.
        bool secondary{false};
        /// A secondary begun with RENDER_PASS_CONTINUE: its in-pass commands
        /// (draws, attachment clears, barriers) are kept as `deferred`
        /// operations and run against the executing primary's render pass
        /// instance by vkCmdExecuteCommands (the inherited framebuffer may be
        /// VK_NULL_HANDLE until then).
        bool continue_pass{false};
        u64 inherited_pass{0};
        u32 inherited_subpass{0};
        u64 inherited_framebuffer{0};
        std::vector<std::function<bool(CommandBufferState_&)>> deferred;
        /// Work that takes effect when a submission of this buffer completes,
        /// in recorded order (sync.cpp: event status, query results).
        std::vector<std::function<void()>> completion_ops;
        /// Tables a draw bound for itself (bind_depth_bounds), kept while
        /// the recording can execute.
        std::vector<std::shared_ptr<::vitreo::graphics::BackendDescriptorTable>> transient_tables;
        /// Recording closed by vkCmdCopyQueryPoolResults, whose results the
        /// host writes: completion_ops[.. ops_end) run once the segment's list
        /// has completed. What the GPU does with the destination after the
        /// copy finds the results there (spec "Queries": the copy executes in
        /// submission order), so the GPU stops for the host before the first
        /// such command (submit_lists), and only there.
        struct Segment {
            std::shared_ptr<::vitreo::graphics::BackendCommandList> list;
            usize ops_end{0};
            /// Entries of Recording::buffers up to here belong to it and the
            /// segments before it.
            usize buffers_end{0};
            ResultCopy copy;
        };
        std::vector<Segment> segments;
        /// A completion operation runs GPU work of its own and waits for it
        /// (a query-result copy into memory the host cannot address).
        bool ops_use_gpu{false};
        /// Submissions of this buffer queued and not yet retired.
        u32 pending_count{0};
        /// The occlusion query between vkCmdBeginQuery and vkCmdEndQuery.
        struct ActiveQuery {
            u64 pool{0};
            u32 query{0};
            std::shared_ptr<::vitreo::graphics::GpuOcclusionCounter> counter;
        } occlusion;
        /// Every occlusion counter this recording began: retired
        /// (GpuOcclusionCounter::retire_completed) when the command buffer is
        /// reset or freed, which happens only out of the pending state, after
        /// the GPU has completed every submission of it.
        std::vector<std::shared_ptr<::vitreo::graphics::GpuOcclusionCounter>> occlusion_counters;
        /// The pipeline-statistics query between vkCmdBeginQuery and
        /// vkCmdEndQuery (statistics.cpp): `views` consecutive queries
        /// (a multiview subpass), counters of `mask`.
        struct ActiveStatistics {
            u64 pool{0};
            u32 query{0};
            u32 mask{0};
            u32 views{1};
            std::shared_ptr<StatisticsTally> tally;
        } statistics;
        /// Compute dispatched in this (secondary) buffer: a primary's
        /// statistics query it executes in does not see it (inheritedQueries).
        bool has_dispatches{false};
        std::array<u8, max_push_constants> push_constants{};
        std::array<PushConstantRange, max_push_constants / sizeof(u32)> push_layouts{};
        std::array<BoundDescriptorSet, max_bound_descriptor_sets> descriptor_sets;
        std::array<BoundDescriptorSet, max_bound_descriptor_sets> graphics_descriptor_sets;
    };
    /// The binding state a deferred secondary draw runs with.
    struct DrawSnapshot {
        u64 graphics_pipeline{0};
        std::array<VertexBinding, kMaxVertexBindings> vertex_bindings{};
        u32 vertex_bindings_set{0};
        u64 index_buffer{0}, index_offset{0};
        u32 index_type{0};
        DynamicValues dynamic;
        std::array<u8, max_push_constants> push_constants{};
        std::array<BoundDescriptorSet, max_bound_descriptor_sets> graphics_descriptor_sets;
    };
    struct BoundTables {
        std::array<const ::vitreo::graphics::BackendDescriptorTable*, ::vitreo::graphics::BACKEND_MAX_DESCRIPTOR_SETS> tables{};
        std::vector<u32> dynamic_offsets;
        u32 sets{0};  ///< bit n: `tables` has set n's
    };
    /// The argument buffers and dynamic offsets of the sets bound at a bind
    /// point for a pipeline over `layout`; nullopt when one is missing,
    /// incompatible, or was updated after binding.
    /// The bound sets' tables and dynamic offsets for a draw/dispatch whose
    /// shaders statically use `used_sets`; false when a used set is unbound,
    /// incompatible or stale.
    [[nodiscard]] bool bound_tables(const CommandBufferState_& state, bool graphics, const PipelineLayoutState& layout,
                                    u32 used_sets, BoundTables& result) const;
    /// The copies between a submission's shadowed linear images and their
    /// canonical bytes (ImageState::linear_shadow): into the textures before
    /// the command buffer runs, back to memory after. Null when it uses none;
    /// `ok` false when a copy could not be recorded (queue.cpp).
    [[nodiscard]] std::shared_ptr<::vitreo::graphics::BackendCommandList>
    linear_shadow_copies(const CommandBufferState_& state, bool to_image, bool& ok);
    /// An image with a linear shadow was created: until then no submission
    /// needs its images and descriptor sets searched for one.
    std::atomic<bool> m_linear_shadow_used{false};
    /// Render pass instance steps (renderpass.cpp).
    void begin_render_pass(Marshaler& m, GuestAddr info, u32 contents);
    [[nodiscard]] bool start_subpass(CommandBufferState_& state);
    [[nodiscard]] bool finish_subpass(CommandBufferState_& state);
    /// The subpass dependencies into the next subpass, as one barrier: what
    /// this one's draws wrote, a later draw may read (its indirect records
    /// included, BackendDrawCall::writes_ordered_by_barriers).
    [[nodiscard]] bool subpass_boundary_barrier(CommandBufferState_& state);
    /// While it lives, the backend's own copies from and to an attachment take
    /// their place among the pass's draws: after those before it, before
    /// those after it. No guest barrier says so (to the guest they are part of
    /// attachment output), and Metal tracks no hazards of a memory heap.
    class AttachmentCopies {
    public:
        explicit AttachmentCopies(::vitreo::graphics::GraphicsBackendDevice& backend);
        ~AttachmentCopies();
        AttachmentCopies(const AttachmentCopies&) = delete;
        AttachmentCopies& operator=(const AttachmentCopies&) = delete;

    private:
        ::vitreo::graphics::GraphicsBackendDevice& m_backend;
    };
    /// Clears `aspects` of an image view's layers [base_layer, +layer_count)
    /// inside the rectangle, with a VkClearValue.
    [[nodiscard]] bool clear_view_region(u64 view, u32 aspects, const std::array<u32, 4>& value, u32 x, u32 y,
                                         u32 width, u32 height, u32 base_layer, u32 layer_count);
    /// ActivePass::undefined of the subpass that begins: the attachments it is
    /// the first to use with VK_ATTACHMENT_LOAD_OP_DONT_CARE, when the render
    /// area is the whole attachment.
    void note_undefined_contents(CommandBufferState_& state) const;
    /// The backend render pass of the current subpass: its colour and
    /// depth/stencil attachments (for draws and vkCmdClearAttachments).
    [[nodiscard]] bool subpass_render_pass(const CommandBufferState_& state,
                                           ::vitreo::graphics::BackendRenderPassDesc& out) const;

    // The mapped guest range aliases the CPU-visible backend heap.
    /// Memory type 0: DEVICE_LOCAL, a GPU-private placement heap (optimal
    /// images are placed in it, so images bound over the same bytes alias).
    /// Memory type 1: DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT, a CPU-visible
    /// heap the guest maps (buffers and linear images).
    static constexpr u32 kPrivateMemoryType = 0;
    static constexpr u32 kHostMemoryType = 1;
    /// A memory heap's bytes as a buffer, for the buffers bound to the
    /// memory: null once that is freed (m_queue_mutex held exclusively).
    struct HeapBuffer {
        const ::vitreo::graphics::BackendBuffer* buffer{nullptr};
    };
    struct MemoryAllocation {
        std::unique_ptr<::vitreo::graphics::BackendHeap> heap;
        std::shared_ptr<HeapBuffer> heap_buffer;
        u64 device{0};
        u64 size{0};
        u32 type{kHostMemoryType};
        u64 dedicated_image{0};
        u64 dedicated_buffer{0};
        /// VkMemoryAllocateFlagsInfo::flags (DEVICE_ADDRESS: buffers bound
        /// here may have SHADER_DEVICE_ADDRESS usage, VUID-03339).
        u32 allocate_flags{0};
        GuestAddr mapped_addr{0};
        usize mapped_size{0};
        /// The buffers bound to it, and some destroyed since: their records
        /// are closed when it is freed. Guarded by m_bound_buffers_lock.
        std::vector<u64> buffers;
        /// An image was bound to it. Guarded by m_bound_buffers_lock.
        bool has_images{false};
    };

    struct BufferState {
        u64 device{0};
        u64 size{0};
        u32 usage{0};
        u64 bound_memory{0};
        u64 bound_offset{0};
        bool bound{false};
        u64 address{0};  ///< GPU address of its first byte, once bound.
        ShaderResourceOwner record{};  ///< Its handle; what updates need, once bound.
        std::shared_ptr<const HeapBuffer> heap;  ///< The bound memory's.
        /// It shares bytes with a ResultBuffer: submissions look closer at
        /// what uses it.
        StickyFlag may_hold_results;
    };

    struct ImageState {
        u64 device{0};
        u32 width{1};
        u32 height{1};
        u32 vk_format{0};
        /// Current layout of every subresource, index layer * mip_levels + mip.
        std::vector<u32> layouts{0};
        u32 image_type{1};    ///< VkImageType (VK_IMAGE_TYPE_2D by default).
        u32 depth{1};
        u32 mip_levels{1};
        u32 array_layers{1};
        u32 samples{1};
        u32 flags{0};         ///< VkImageCreateFlags.
        u32 memory_type_bits{1};
        const vulkan_formats::Format* format{nullptr};
        std::unique_ptr<::vitreo::graphics::BackendTexture3D> texture3d;
        [[nodiscard]] u32& layout_of(u32 layer, u32 mip) { return layouts[layer * mip_levels + mip]; }
        u64 memory_size{0};
        u64 memory_alignment{256};
        u64 swapchain{0};
        /// Its live image views, so destroying it does not search them all.
        std::vector<u64> views;
        ::vitreo::graphics::PixelFormat pixel_format{::vitreo::graphics::PixelFormat::Unknown};
        u32 usage{0};
        /// VkImageStencilUsageCreateInfo::stencilUsage of a format with a
        /// stencil aspect (equal to `usage` when the structure is absent).
        u32 stencil_usage{0};
        bool linear_tiling{false};
        /// A linear image with mips, layers or depth: the guest's bytes in the
        /// bound memory are canonical at `linear_levels` (what
        /// vkGetImageSubresourceLayout reports), and the GPU works on an
        /// optimal texture copied from them before, and back after, every
        /// submission that uses the image.
        bool linear_shadow{false};
        struct LinearLevel {
            u64 offset{0};
            u64 row_pitch{0};
            u64 depth_pitch{0};  ///< One 2D slice of this level.
            u64 array_pitch{0};  ///< One array layer of this level (all its slices).
        };
        std::vector<LinearLevel> linear_levels;
        bool mutable_format{false};
        u64 bound_memory{0};
        u64 bound_offset{0};
        bool bound{false};
        /// VkImageSwapchainCreateInfoKHR::swapchain: the image binds only to
        /// that swapchain's images (VkBindImageMemorySwapchainInfoKHR).
        u64 swapchain_binding{0};
        /// A texture shared by a swapchain image and the images bound to its
        /// memory (VkBindImageMemorySwapchainInfoKHR); `texture` then borrows.
        std::shared_ptr<::vitreo::graphics::BackendTexture2D> texture_owner;
        struct TextureDeleter {
            bool borrowed{false};
            TextureDeleter() = default;
            TextureDeleter(std::default_delete<::vitreo::graphics::BackendTexture2D>) noexcept {}
            template <class Texture>  // instantiated where the type is complete
            void operator()(Texture* texture) const noexcept {
                if (!borrowed) delete texture;
            }
        };
        std::unique_ptr<::vitreo::graphics::BackendTexture2D, TextureDeleter> texture;
    };

    struct ImageViewState {
        u64 device{0};
        u64 image{0};
        u32 format{0};
        u32 usage{0};
        u32 base_mip{0};
        u32 mip_count{0};
        std::array<u32, 4> components{};
        u32 view_type{1};     ///< VkImageViewType (VK_IMAGE_VIEW_TYPE_2D by default).
        u32 aspect{0};        ///< VkImageAspectFlags of the subresource range.
        u32 base_layer{0};
        u32 layer_count{1};
        ::vitreo::graphics::PixelFormat pixel_format{::vitreo::graphics::PixelFormat::Unknown};
        /// D3D12 Shader4ComponentMapping of `components` (0 = identity).
        u16 component_mapping{0};
        /// The view as a shader reads it, resolved once at creation, and the
        /// texture it belongs to. Empty when the backend cannot promise the
        /// handle stays (prepare_shader_view): resolved at each write then.
        ::vitreo::graphics::BackendPreparedTextureView prepared{};
        const ::vitreo::graphics::BackendTexture2D* prepared_from{nullptr};
        u64 prepared_storage{0};  ///< BackendTexture2D::storage_generation then.
        ShaderResourceOwner record{};  ///< Its handle, and what updates need.
    };
    /// Fills in the record of a bound buffer with an `address`.
    static void describe_buffer(const BufferState& buffer);
    /// The size of the buffer with @p handle, if it is there.
    [[nodiscard]] std::optional<u64> buffer_size(u64 handle) const;
    /// Notes that `buffer` lies in `memory`, whose address its record has.
    void note_bound_buffer(MemoryAllocation& memory, BufferState& buffer);
    /// Notes that images lie in [begin, end) of `memory`.
    void note_bound_image(MemoryAllocation& memory, u64 begin, u64 end);
    /// Notes that a descriptor or an address the application has names the
    /// buffer of `record`: shaders may reach it without a command that names it.
    void note_shader_visible(ShaderResource& record) const {
        if (!record.shader_visible.is_set()) mark_shader_visible(record);
    }
    void mark_shader_visible(ShaderResource& record) const;
    /// `buffer`, bound to `memory`, is the destination of a query-result copy.
    [[nodiscard]] std::shared_ptr<const ResultBuffer> result_buffer(MemoryAllocation& memory, BufferState& buffer);
    /// No update may name the buffers of a `memory` that is freed any more.
    /// With m_queue_mutex held exclusively.
    void close_bound_buffers(const MemoryAllocation& memory);
    /// The volume a shader reads through a 3D view of a 3D image; null when
    /// the backend cannot make it.
    [[nodiscard]] static ::vitreo::graphics::BackendTexture3D* shader_volume(const ImageViewState& view,
                                                                            const ImageState& image);
    /// Fills in the record of a view that is read by shaders.
    static void describe_view(const ImageViewState& view, const ImageState& image);
    /// Takes images out of their table whose textures are about to go; no
    /// update finds their views from here on. With m_queue_mutex held
    /// exclusively.
    void erase_images(std::span<const u64> handles);

public:
    // Render pass data, shared with the helpers in renderpass.cpp.
    struct AttachmentDesc {
        u32 format{0}, samples{1};
        u32 load{0}, store{0}, stencil_load{0}, stencil_store{0};
        u32 initial{0}, final{0};
        /// First and last subpass that reference the attachment (load ops run
        /// at the first; ~0u when no subpass uses it).
        u32 first_subpass{~0u}, last_subpass{0};
    };
    struct AttachmentRef {
        u32 attachment{~0u};  ///< VK_ATTACHMENT_UNUSED when unused.
        u32 layout{0};
        u32 aspect{0};        ///< Input attachments: the aspects read.
    };
    struct SubpassDesc {
        std::vector<AttachmentRef> inputs, colors, resolves;
        AttachmentRef depth;
        AttachmentRef depth_resolve;
        u32 depth_resolve_mode{0}, stencil_resolve_mode{0};
        std::vector<u32> preserve;
        /// Multiview: bit v renders view v into layer v of every attachment
        /// (0: not a multiview subpass).
        u32 view_mask{0};
    };
    struct RenderPassState {
        u64 device{0};
        std::vector<AttachmentDesc> attachments;
        std::vector<SubpassDesc> subpasses;
        /// An external dependency into or out of the pass covers shader
        /// writes: the backend's encoder must not span that end of it.
        bool shader_writes_enter{false}, shader_writes_leave{false};
        /// The external dependencies' stages (GraphicsBackendDevice::kStage*).
        u32 enter_before{0}, enter_after{0}, leave_before{0}, leave_after{0};
        void note_external_dependency(u32 src, u32 dst, u32 src_stages, u32 dst_stages, u32 src_access);
        /// Render pass compatibility (Vulkan spec "Render Pass Compatibility"):
        /// attachment formats and sample counts, and the subpass references.
        [[nodiscard]] bool compatible(const RenderPassState& other) const;
    };

private:

    struct ShaderModuleState {
        u64 device{0};
        std::unique_ptr<u32[]> words;
        usize word_count{0};
    };

    struct ComputeDescriptor {
        u32 set, binding, slot;
        usize minimum_size;
    };

    struct PipelineState {
        u64 device{0};
        std::unique_ptr<GraphicsPipelineState> graphics;
        std::unique_ptr<::vitreo::graphics::BackendComputePipeline> compute;
        std::array<u32, 3> local_size{};
        PushConstantRange compute_push;
        bool uses_push_constants{false};
        std::shared_ptr<const PipelineLayoutState> layout;
        std::vector<ComputeDescriptor> descriptors;
        bool needs_buffer_sizes{false};
        /// Created with VK_PIPELINE_CREATE_DISPATCH_BASE_BIT: the base
        /// workgroup is read from push-constant bytes 128..139.
        bool dispatch_base{false};
        /// Descriptor sets the pipeline's shaders statically use (bit n =
        /// set n): only these must be bound at a draw or dispatch
        /// (VUID-vkCmdDraw-None-08600 / vkCmdDispatch-None-08600).
        u32 used_sets{0};
        /// The translated compute entry point (VITREO_VULKAN_DISPATCH_TRACE).
        std::string entry;
    };
    void record_dispatch(Marshaler& m, bool indirect, bool base = false);
    /// VITREO_VULKAN_DISPATCH_TRACE: one line naming a dispatch's entry
    /// point, group counts and the uniform buffers it reads, as they are now.
    void trace_dispatch(const CommandBufferState_& state, const PipelineState& pipeline,
                        const ::vitreo::graphics::BackendDispatchCall& call) const;
    /// A span of the command buffer's upload scratch (draws.cpp).
    struct UploadSpan {
        ::vitreo::graphics::BackendBuffer* buffer{nullptr};
        u64 offset{0};
        u64 address{0};
        u8* host{nullptr};
    };
    /// Its bytes may be another recording's; with @p zeroed they are 0.
    [[nodiscard]] std::optional<UploadSpan> upload(CommandBufferState_& state, usize bytes, bool zeroed = false);
    static constexpr u32 kLookupsPerHold = 32;
    /// Every per-recording value a fresh or reset command buffer starts without.
    void reset_recording(CommandBufferState_& state);
    /// Puts the upload blocks only @p state holds on the shelf below, and
    /// takes one from it (null: none there).
    void keep_upload_blocks(CommandBufferState_& state);
    [[nodiscard]] std::shared_ptr<::vitreo::graphics::BackendHeap> take_upload_block();
    std::mutex m_spare_uploads_mutex;
    std::vector<std::shared_ptr<::vitreo::graphics::BackendHeap>> m_spare_uploads;
    /// HoistedCompute's blocks, and what they take together.
    std::vector<std::shared_ptr<::vitreo::graphics::BackendHeap>> m_spare_stage_blocks;
    u64 m_spare_stage_bytes{0};
    /// The arena a subpass's tessellated draws share, for new recordings.
    std::atomic<u64> m_stage_arena_bytes{u64{64} << 20};
    /// Whether a direct or indirect draw of `state` changes nothing but
    /// `state` (no helper pipeline, statistics or shared scratch texture), so
    /// it may be recorded with StateMutex::objects held shared.
    [[nodiscard]] bool draw_changes_only_its_command_buffer(const CommandBufferState_& state) const;
    /// Tells the backend that the recording's occlusion counters will count
    /// no more (a reset or freed command buffer, never pending).
    static void retire_occlusion_counters(CommandBufferState_& state);
    enum class DrawKind { Direct, Indexed, Indirect, IndexedIndirect, IndirectCount, IndexedIndirectCount };
    void record_draw(Marshaler& m, DrawKind kind);
    /// One draw of the bound graphics pipeline; `indirect` (buffer, offset)
    /// supplies the counts when its buffer is set.
    struct DrawParams {
        bool indexed{false};
        u32 count{0}, instances{0}, first{0}, first_instance{0};
        i32 vertex_offset{0};
        const ::vitreo::graphics::BackendBuffer* indirect{nullptr};
        u64 indirect_offset{0};
        /// The draw's index within a multi-draw (DrawIndex).
        u32 draw_index{0};
        /// Run from a secondary command buffer inside a subpass begun with
        /// VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS.
        bool from_secondary{false};
    };
    /// One vkCmdDraw* call, decoded (draws.cpp).
    struct DrawRequest {
        DrawKind kind{DrawKind::Direct};
        DrawParams params;
        u64 buffer{0}, offset{0}, count_buffer{0}, count_offset{0};
        u32 draw_count{0}, stride{0};
    };
    /// The backend pass a draw with `samples` goes into; null when an object
    /// the current subpass needs is gone.
    [[nodiscard]] const ::vitreo::graphics::BackendRenderPassDesc* draw_pass(CommandBufferState_& state, u32 samples);
    /// The next draw is in another subpass, or in none.
    static void leave_subpass(CommandBufferState_& state);
    /// What the bound pipeline's draws in the current subpass share; null
    /// when it cannot draw there.
    [[nodiscard]] DrawState* draw_state(CommandBufferState_& state);
    /// draw_once for a pipeline that needs nothing but its own draw call:
    /// only what changed since the last draw is made again.
    [[nodiscard]] bool draw_plain(CommandBufferState_& state, DrawState& drawing, const DrawParams& params);
    [[nodiscard]] bool execute_draw(CommandBufferState_& state, const DrawRequest& request, bool from_secondary);
    /// Pipeline statistics (statistics.cpp). The input-assembly, vertex and
    /// clipping counters of one draw command (before anything skips it);
    /// false when the copies it needs could not be recorded.
    [[nodiscard]] bool count_draw_statistics(CommandBufferState_& state, const GraphicsPipelineState& pipeline,
                                             const DrawParams& params);
    /// The fragment-counting variant of a pipeline, or null (logged).
    [[nodiscard]] const ::vitreo::graphics::BackendPipeline* statistics_fragment_pipeline(GraphicsPipelineState& pipeline);
    /// CSInvocations of one dispatch; a non-null `indirect` holds the
    /// VkDispatchIndirectCommand at `indirect_offset` on the GPU.
    [[nodiscard]] bool count_dispatch_statistics(CommandBufferState_& state, const std::array<u32, 3>& local,
                                                 const std::array<u32, 3>& groups,
                                                 const ::vitreo::graphics::BackendBuffer* indirect, u64 indirect_offset);
    /// One vkCmdClearAttachments call, decoded (transfers.cpp).
    struct ClearAttachmentsRequest {
        struct Attachment {
            u32 aspect{0}, color_index{0};
            std::array<u32, 4> value{};
        };
        struct Rect {
            i32 x{0}, y{0};
            u32 w{0}, h{0}, layer{0}, layers{0};
        };
        std::vector<Attachment> attachments;
        std::vector<Rect> rects;
    };
    [[nodiscard]] bool execute_clear_attachments(CommandBufferState_& state, const ClearAttachmentsRequest& request);
    [[nodiscard]] bool draw_once(CommandBufferState_& state, const DrawParams& params);
    /// The depth bounds test of a draw into @p pass (draws.cpp): the depth
    /// attachment's layers -- a copy of them as they are now, when the draw
    /// writes depth -- and the bounds, bound to the fragment stage at the
    /// pipeline's depth_bounds_set.
    [[nodiscard]] bool bind_depth_bounds(CommandBufferState_& state, const GraphicsPipelineState& pipeline,
                                         const ::vitreo::graphics::BackendRenderPassDesc& pass,
                                         ::vitreo::graphics::BackendDrawCall& call);
    /// Depth-attachment copies the depth bounds test reads, by (device,
    /// format, width, height, layers, samples); reused in command order.
    std::map<std::tuple<u64, u32, u32, u32, u32, u32>, std::unique_ptr<::vitreo::graphics::BackendTexture2D>>
        m_depth_bounds_copies;
    /// A draw of a pipeline with a geometry stage, or of an adjacency
    /// topology without one (geometry.cpp): the GPU assembles the draw's
    /// primitives, then passes A, B and C (or the main-primitive list).
    /// With @p rasterize false (rasterizer discard, an empty scissor, both
    /// faces culled) only passes A and B run, for a statistics query.
    [[nodiscard]] bool draw_geometry(CommandBufferState_& state, PipelineState& entry, const DrawParams& params,
                                     const ::vitreo::graphics::BackendRenderPassDesc& pass_desc,
                                     ::vitreo::graphics::BackendDrawCall& call, bool rasterize);

    /// A tessellated draw (tessellation.cpp), after draw_once built the
    /// fixed-function state and the descriptor tables into @p call.
    [[nodiscard]] bool draw_tessellation(CommandBufferState_& state, PipelineState& entry, const DrawParams& params,
                                         const ::vitreo::graphics::BackendRenderPassDesc& pass_desc,
                                         ::vitreo::graphics::BackendDrawCall& call, bool rasterize);
    /// Record @p call to run in @p step before the subpass being recorded.
    [[nodiscard]] bool hoist(CommandBufferState_& state, HoistStep step, ::vitreo::graphics::BackendDispatchCall& call);
    /// The subpass's draws are recorded: move what they hoisted ahead of it.
    [[nodiscard]] bool flush_hoisted(CommandBufferState_& state);
    /// The recording is over; with @p keep the GPU has done with its blocks.
    void release_hoisted(CommandBufferState_& state, bool keep);
    [[nodiscard]] std::shared_ptr<::vitreo::graphics::BackendHeap> take_stage_block(CommandBufferState_& state, u64 bytes,
                                                                                    bool shared);
    /// GPU-only memory, and an argument record, of the recording.
    [[nodiscard]] std::optional<UploadSpan> take_scratch(CommandBufferState_& state, u64 bytes);
    [[nodiscard]] std::optional<UploadSpan> take_stage_args(CommandBufferState_& state);
    /// The memory GPU-sized draws share, empty where the subpass begins.
    [[nodiscard]] bool use_stage_arena(CommandBufferState_& state);
    /// Set the words at @p address before the subpass's other hoisted work.
    [[nodiscard]] bool fill_stage_words(CommandBufferState_& state, u64 address, std::span<const u32> words);
    /// A kernel of tessellation_kernels.hpp; null when it does not compile.
    [[nodiscard]] const ::vitreo::graphics::BackendComputePipeline* tessellation_kernel(u32 kernel);
    /// The active statistics query's words for tessellated draws; 0 on
    /// failure.
    [[nodiscard]] u64 tessellation_record(CommandBufferState_& state);

    // Phases of draw_once, defined and called only in draws.cpp.
    /// Pipeline, viewports, scissors and rasterization; false when they
    /// leave nothing to rasterize to.
    bool set_fixed_state(const CommandBufferState_& state, DrawState& drawing, ::vitreo::graphics::BackendDrawCall& call);
    [[nodiscard]] bool bind_draw_sets(CommandBufferState_& state, DrawState& drawing,
                                      ::vitreo::graphics::BackendDrawCall& call);
    [[nodiscard]] bool bind_draw_vertices(CommandBufferState_& state, const GraphicsPipelineState& pipeline,
                                          ::vitreo::graphics::BackendDrawCall& call);
    /// The vertex buffers a shader pulls from: the word-aligned address of
    /// each of @p bindings into @p slots, {first byte from it, indices the
    /// range holds} at two @p words a binding number, and its heap's buffer
    /// into @p heaps. @p readable: vertex_pull_slot. Every draw route with a
    /// vertex shader fills its table here. False for a binding that is not
    /// bound.
    [[nodiscard]] bool pull_vertices(CommandBufferState_& state,
                                     std::span<const ::vitreo::graphics::VertexPullBindingUse> bindings, u64* slots,
                                     u32* words, u64 readable, const ::vitreo::graphics::BackendBuffer** heaps);
    [[nodiscard]] bool apply_draw_depth_stencil(
        const CommandBufferState_& state, const GraphicsPipelineState& pipeline,
        const RenderPassState& pass, ::vitreo::graphics::BackendDrawCall& call);
    [[gnu::always_inline]] [[nodiscard]] std::optional<bool> set_draw_indices(
        CommandBufferState_& state, const GraphicsPipelineState& pipeline, const DrawParams& params,
        bool direct, ::vitreo::graphics::BackendDrawCall& call);
    [[gnu::always_inline]] [[nodiscard]] bool submit_draw(
        CommandBufferState_& state, PipelineState& entry,
        const ::vitreo::graphics::BackendRenderPassDesc& pass_desc, ::vitreo::graphics::BackendDrawCall& call);
    void record_set_dynamic(Marshaler& m, u32 which);
    struct HelperKernel {
        std::unique_ptr<::vitreo::graphics::BackendComputePipeline> pipeline;
        std::array<u32, 4> buffer_index{};
        u32 local_size{64};
    };
    /// Compute kernels the frontend runs on the GPU (GLSL compiled once).
    enum class HelperKind { Fan, Count, Depth, Assembly };
    std::array<HelperKernel, 4> m_helpers;
    /// tessellation_kernels.hpp, by Kernel.
    std::array<std::unique_ptr<::vitreo::graphics::BackendComputePipeline>, 4> m_tessellation_kernels;
    /// Guards m_helpers: recording threads share StateMutex::objects.
    std::mutex m_helpers_mutex;
    [[nodiscard]] HelperKernel* helper_kernel(HelperKind kind);
    /// vkCmdBlitImage pipelines (blit.cpp), per output kind, source
    /// dimension and target format.
    struct BlitPipeline {
        std::unique_ptr<::vitreo::graphics::BackendPipeline> pipeline;
        u32 texture_index{0}, sampler_index{0};
    };
    std::unordered_map<u64, BlitPipeline> m_blit_pipelines;
    [[nodiscard]] const BlitPipeline* blit_pipeline(int kind, bool volume, ::vitreo::graphics::PixelFormat target);
    /// Runs the depth codec kernel: `mode` 0 float->unorm24, 1 unorm24->float,
    /// 2 float->unorm16 (two per word), 3 unorm16->float; `count` texels.
    [[nodiscard]] bool run_depth_codec(const UploadSpan& src, const UploadSpan& dst, u32 count, u32 mode);
    /// One VkPipelineShaderStageCreateInfo, validated, with its
    /// specialization applied and (robustBufferAccess) its buffer accesses
    /// bounded (pipelines.cpp).
    struct PreparedStage {
        u32 stage{0};
        std::vector<u32> words;
        std::string entry;
    };
    [[nodiscard]] u32 prepare_stage(Marshaler& m, GuestAddr stage, u64 device, PreparedStage& out);
    /// The VkPipelineCreateFlags this device accepts, and derivative rules.
    [[nodiscard]] u32 check_pipeline_flags(Marshaler& m, u32 flags, u64 base_handle, i32 base_index, u32 index,
                                           const std::vector<u32>& batch_flags, u64 device);
    /// Holds @p lock (m_queue_mutex) on entry and on return; releases it while
    /// the shaders are translated and the backend pipeline is compiled.
    [[nodiscard]] u32 create_graphics_pipeline(Marshaler& m, u64 device, GuestAddr info, u32 index,
                                               const std::vector<u32>& batch_flags, u64& handle,
                                               std::unique_lock<StateMutex>& lock);
    /// What create_graphics_pipeline carries from one of its steps to the
    /// next (pipelines.cpp).
    struct GraphicsPipelineBuild {
        PreparedStage vertex_stage, fragment_stage, geometry_stage, control_stage, evaluation_stage;
        bool has_fragment{false};
        bool has_geometry{false};
        bool has_tessellation{false};
        /// VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT.
        bool lower_left_origin{false};
        /// The depth bounds test applies (rasterizing, a depth aspect).
        bool depth_bounds{false};
        /// rasterizerDiscardEnable is off.
        bool rasterizing{false};
        /// Bit i: the subpass's colour attachment i is used.
        u32 color_mask_bits{0};
        /// The sample count every used attachment of the subpass shares.
        u32 attachment_samples{0};
        u32 sample_mask{0xFFFFFFFFu};
        bool alpha_to_coverage{false};
        bool dual_source{false};
        u32 cull_count{0};
        u32 cull_location{0};
        /// A stage's compute pipeline while Metal compiles it on a thread of
        /// its own, and the place in the pipeline's state it is for. None
        /// outlives the creation: a future's destructor waits.
        struct Kernel {
            struct Made {
                std::unique_ptr<::vitreo::graphics::BackendComputePipeline> pipeline;
                std::string failure;
            };
            const char* name;
            std::unique_ptr<::vitreo::graphics::BackendComputePipeline>* place;
            std::future<Made> made;
        };
        std::vector<Kernel> kernels;
    };
    // The steps of create_graphics_pipeline, in the order it runs them.
    [[nodiscard]] u32 read_graphics_stages(Marshaler& m, u64 device, u32 stage_count, GuestAddr stages,
                                           GraphicsPipelineBuild& build);
    [[nodiscard]] static u32 read_graphics_dynamic_states(Marshaler& m, GuestAddr dynamic_state,
                                                          GraphicsPipelineState& state);
    [[nodiscard]] u32 read_graphics_rasterization(Marshaler& m, u64 device, GuestAddr raster_state,
                                                  GraphicsPipelineState& state);
    [[nodiscard]] u32 read_graphics_vertex_input(Marshaler& m, u64 device, GuestAddr vertex_input,
                                                 GuestAddr input_assembly, GuestAddr raster_state,
                                                 GraphicsPipelineState& state, ::vitreo::graphics::VertexPullLayout& pull);
    [[nodiscard]] u32 read_graphics_viewports(Marshaler& m, u64 device, GuestAddr viewport_state,
                                              GraphicsPipelineState& state);
    [[nodiscard]] u32 read_graphics_multisample(Marshaler& m, u64 device, GuestAddr multisample_state,
                                                GraphicsPipelineState& state, GraphicsPipelineBuild& build);
    [[nodiscard]] u32 read_graphics_depth_stencil(Marshaler& m, u64 device, GuestAddr depth_stencil_state,
                                                  GraphicsPipelineState& state);
    [[nodiscard]] u32 read_graphics_color_blend(Marshaler& m, u64 device, GuestAddr blend_state, const SubpassDesc& sub,
                                                GraphicsPipelineState& state, ::vitreo::graphics::BackendPipelineDesc& desc,
                                                bool& dual_source);
    [[nodiscard]] static u32 apply_graphics_view_index_and_cull(u32 view_mask, GraphicsPipelineBuild& build);
    [[nodiscard]] static u32 compile_graphics_vertex(const PipelineLayoutState& pipeline_layout,
                                                     const ::vitreo::graphics::VertexPullResult& pulled,
                                                     const ::vitreo::graphics::VertexPullLayout& pull,
                                                     const GraphicsPipelineBuild& build,
                                                     GraphicsPipelineState& state, ::vitreo::graphics::BackendPipelineDesc& desc,
                                                     u32& used_sets);
    /// VkPipelineTessellationStateCreateInfo (with tessellation stages).
    [[nodiscard]] static u32 read_graphics_tessellation(Marshaler& m, GuestAddr tessellation_state,
                                                        GraphicsPipelineState& state, GraphicsPipelineBuild& build);
    /// A stage of an emulated geometry or tessellation pipeline as a
    /// compute pipeline: its own buffers are `table`, at
    /// BACKEND_VERTEX_BUFFER_BASE in descriptor set `set`.
    struct StageKernel {
        const std::vector<u32>& words;
        const std::string& entry;
        u32 stage;
        u32 set;
        const ::vitreo::graphics::MslVulkanSet& table;
    };
    /// Translates it and starts its compilation; finish_stage_kernels puts
    /// the pipeline in @p place, which stays where it is until then.
    [[nodiscard]] u32 compile_stage_kernel(const PipelineLayoutState& pipeline_layout, const StageKernel& kernel,
                                           GraphicsPipelineBuild& build, u32& used_sets,
                                           std::unique_ptr<::vitreo::graphics::BackendComputePipeline>& place,
                                           bool& uses_push);
    [[nodiscard]] static u32 finish_stage_kernels(GraphicsPipelineBuild& build);
    /// The tessellation stages of a pipeline being created (pipelines.cpp):
    /// translates the vertex and control shaders to kernels and makes
    /// build.vertex_stage the evaluation shader's form.
    [[nodiscard]] u32 compile_graphics_tessellation(const PipelineLayoutState& pipeline_layout,
                                                    GraphicsPipelineBuild& build,
                                                    const ::vitreo::graphics::VertexPullLayout& pull,
                                                    GraphicsPipelineState& state,
                                                    ::vitreo::graphics::BackendPipelineDesc& desc, u32& used_sets,
                                                    u32& evaluation_set);
    /// The device's own kernels a tessellated pipeline's draws need are
    /// compiled (tessellation.cpp): with the pipeline, not at its first draw.
    [[nodiscard]] bool tessellation_kernels_ready(const GraphicsPipelineState& state);
    /// The geometry stage of a pipeline being created (pipelines.cpp):
    /// translates passes A and B and makes build.vertex_stage pass C.
    [[nodiscard]] u32 compile_graphics_geometry(const PipelineLayoutState& pipeline_layout, GraphicsPipelineBuild& build,
                                                const ::vitreo::graphics::VertexPullLayout& pull,
                                                GraphicsPipelineState& state, u32& used_sets);
    [[nodiscard]] static u32 compile_graphics_fragment(
        const PipelineLayoutState& pipeline_layout, GraphicsPipelineBuild& build, GraphicsPipelineState& state,
        ::vitreo::graphics::BackendPipelineDesc& desc, u32& used_sets,
        std::shared_ptr<GraphicsPipelineState::StatisticsSource>& statistics_source);
    [[nodiscard]] static u32 describe_graphics_targets(const RenderPassState& pass, const SubpassDesc& sub,
                                                       const GraphicsPipelineState& state,
                                                       const GraphicsPipelineBuild& build,
                                                       ::vitreo::graphics::BackendPipelineDesc& desc);

    struct SamplerState {
        u64 device{0};
        ::vitreo::graphics::BackendSamplerDesc desc;
        /// VkSamplerCreateInfo::mipLodBias, applied in the shader (Metal
        /// samplers have no bias).
        float lod_bias{0.0f};
        u64 word{0};  ///< GraphicsBackendDevice::sampler_word.
        ShaderResourceOwner record{};  ///< Its handle, and what updates need.
    };

    struct PipelineCacheState {
        u64 device{0};
    };

    struct FramebufferState {
        u64 device{0};
        u64 render_pass{0};
        std::vector<u64> views;
        u32 width{0};
        u32 height{0};
        u32 layers{1};
        /// VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT: `views` is empty and each
        /// render pass instance names its views (VkRenderPassAttachmentBeginInfo)
        /// matching these descriptions.
        bool imageless{false};
        struct AttachmentInfo {
            u32 flags{0}, usage{0}, width{0}, height{0}, layers{0};
            std::vector<u32> formats;
        };
        std::vector<AttachmentInfo> infos;
    };
    struct InstanceState {
        GuestAddr physical_device;
        u32 api_version;
        bool surface_enabled{false};
        bool win32_surface_enabled{false};
        bool surface_caps2_enabled{false};
        bool properties2_enabled{false};
        bool device_group_creation_enabled{false};
        /// The dispatch key: the first pointer of the instance and of its
        /// physical device.
        GuestAddr dispatch{0};
        /// Created through a layer chain: the trampoline owns the guest objects.
        bool layered{false};
    };

    // -- Layer support state (layers.cpp) --
    enum class DispatchKind : u8 { Global, Instance, PhysicalDevice, Device, Queue, CommandBuffer };
    struct ExportInfo {
        std::string name;
        DispatchKind kind{DispatchKind::Global};
    };
    struct LayerLibrary {
        vulkan_layers::LayerManifest manifest;
        usize discovery_index{0};
        GuestAddr module{0};
        GuestAddr gipa{0}, gdpa{0}, gpdpa{0};
    };
    struct InstanceChain {
        GuestAddr instance{0}, physical{0}, dispatch{0};
        std::vector<LayerLibrary> layers;  ///< top (application side) first
        std::vector<GuestAddr> table;      ///< chain entry per export index
    };
    struct DeviceChain {
        GuestAddr device{0}, dispatch{0};
        std::shared_ptr<InstanceChain> instance;
        std::vector<GuestAddr> table;
        std::map<u32, GuestAddr> unknown;  ///< resolved unknown-command slots
    };
    /// Objects a layered vkCreateInstance / vkCreateDevice trampoline made
    /// before the chain reaches the terminator, and the extension names the
    /// enabled layers provide (the terminator does not see them as its own).
    struct PendingObject {
        GuestAddr object{0}, second{0}, dispatch{0};
        std::vector<std::string> layer_extensions;
    };
    class GuestScratch;
    [[nodiscard]] static DispatchKind dispatch_kind(std::string_view name);
    [[nodiscard]] static bool instance_level(DispatchKind kind) noexcept {
        return kind == DispatchKind::Instance || kind == DispatchKind::PhysicalDevice;
    }
    [[nodiscard]] vulkan_layers::DiscoverySources discovery_sources(bool wide) const;
    [[nodiscard]] GuestAddr unknown_slot_address(std::string_view name);
    [[nodiscard]] GuestAddr allocate_object(Marshaler& m, GuestAddr dispatch);
    void release_object(GuestAddr object);
    [[nodiscard]] GuestAddr terminator_address(std::string_view name);
    [[nodiscard]] GuestAddr internal_address(std::string_view full_name);
    [[nodiscard]] GuestAddr export_address(std::string_view name);
    [[nodiscard]] u64 call_guest(Marshaler& m, GuestAddr function, std::initializer_list<u64> args);
    [[nodiscard]] std::shared_ptr<InstanceChain> instance_chain_for(Marshaler& m, GuestAddr handle);
    [[nodiscard]] std::shared_ptr<DeviceChain> device_chain_for(Marshaler& m, GuestAddr handle);
    [[nodiscard]] std::vector<std::pair<std::string, u32>> instance_extension_list() const;
    [[nodiscard]] std::vector<std::pair<std::string, u32>> device_extension_list() const;
    void write_extensions(Marshaler& m, GuestAddr count, GuestAddr output,
                          const std::vector<std::pair<std::string, u32>>& extensions);
    void write_layer_properties(Marshaler& m, GuestAddr count, GuestAddr output,
                                const std::vector<vulkan_layers::LayerManifest>& layers);
    void enumerate_instance_extensions(Marshaler& m, GuestAddr layer, GuestAddr count, GuestAddr output);
    void enumerate_instance_layers(Marshaler& m, GuestAddr count, GuestAddr output);
    static void enumerate_instance_version(Marshaler& m, GuestAddr version);
    /// Pre-instance chains (LoaderLayerInterface.md "Pre-Instance Functions");
    /// false when no enabled implicit layer intercepts `command`.
    [[nodiscard]] bool run_pre_instance(Marshaler& m, std::string_view command, std::vector<u64> args);
    void create_instance_core(Marshaler& m, GuestAddr info, GuestAddr output, const PendingObject* pending);
    void create_layered_instance(Marshaler& m, GuestAddr info, GuestAddr output,
                                 const std::vector<vulkan_layers::LayerManifest>& discovered,
                                 const std::vector<vulkan_layers::LayerManifest>& activated);
    void destroy_instance_core(GuestAddr instance, bool terminator);
    void create_device_core(Marshaler& m, const PendingObject* pending);
    void create_layered_device(Marshaler& m, const std::shared_ptr<InstanceChain>& chain);
    void destroy_device_core(GuestAddr device, bool terminator);
    void resolve_terminator_proc_addr(Marshaler& m, bool instance_query);
    [[nodiscard]] bool resolve_allowed(GuestAddr object, bool instance_query, std::string& name);
    /// The chain's vkGetDeviceQueue / 2 / vkAllocateCommandBuffers, then the
    /// returned objects get the device's dispatch key (the trampoline's job);
    /// false when the device has no chain.
    [[nodiscard]] bool layered_object_call(Marshaler& m, std::string_view command);
    void unload_layers(std::vector<LayerLibrary>& layers);

    LayerServices m_layer;
    std::vector<ExportInfo> m_exports;
    std::unordered_map<std::string, u32> m_export_index;
    mutable std::shared_mutex m_chain_mutex;
    std::unordered_map<GuestAddr, std::shared_ptr<InstanceChain>> m_instance_chains;  ///< by dispatch key
    std::unordered_map<GuestAddr, std::shared_ptr<DeviceChain>> m_device_chains;      ///< by dispatch key
    std::atomic<usize> m_chain_count{0};
    std::unordered_map<GuestAddr, PendingObject> m_pending_instances;  ///< by instance handle
    std::unordered_map<GuestAddr, PendingObject> m_pending_devices;    ///< by device handle
    std::mutex m_address_mutex;
    std::unordered_map<std::string, GuestAddr> m_internal_addresses;
    std::vector<std::string> m_unknown_names;  ///< command name per unknown slot
    std::mutex m_object_mutex;
    std::vector<GuestAddr> m_free_objects;
    GuestAddr m_object_next{0}, m_object_end{0};
    struct SurfaceState {
        GuestAddr instance;
        GuestAddr hwnd;
        std::weak_ptr<const void> window_lifetime;
    };
    struct SwapchainState {
        u64 device;
        u64 surface;
        SurfaceState window;
        u32 width;
        u32 height;
        u32 group_modes{1};  // VkDeviceGroupSwapchainCreateInfoKHR::modes (LOCAL when absent)
        bool immediate{false};  // VK_PRESENT_MODE_IMMEDIATE_KHR: present without vsync
        /// VkSurfaceFullScreenExclusiveInfoEXT (DEFAULT when absent) and the
        /// HMONITOR of its Win32 companion.
        u32 full_screen{0};
        u64 monitor{0};
        /// Given up by vkReleaseFullScreenExclusiveModeEXT: no presents until
        /// it is acquired again.
        bool full_screen_released{false};
        bool retired{false};
        /// A queued present did not reach the window: the next acquire or
        /// present reports VK_ERROR_OUT_OF_DATE_KHR.
        bool present_failed{false};
        std::vector<u64> images;
        std::vector<bool> acquired;
        /// When each image was last given back (0: never presented), counted
        /// by `releases`: vkAcquireNextImageKHR hands out the oldest.
        std::vector<u64> released;
        u64 releases{0};
        std::shared_ptr<void> view;
        std::unique_ptr<::vitreo::graphics::BackendSwapChain> backend;
    };
    [[nodiscard]] bool wsi_available() const;
    [[nodiscard]] bool full_screen_available() const;
    /// The swapchain with exclusive full-screen access (one per process: the
    /// guest has one desktop) and what giving it back must undo.
    struct FullScreenHold {
        u64 swapchain{0};
        u64 hwnd{0};
        u32 width{0}, height{0};
        bool mode_changed{false};
        /// False when the application's own display mode already presents it.
        bool entered{false};
        std::optional<std::array<i32, 4>> restore;
    };
    std::optional<FullScreenHold> m_full_screen;  // m_queue_mutex
    void leave_full_screen(const FullScreenHold& hold);
    /// Ends the access of a destroyed swapchain. Without m_queue_mutex: it
    /// sends window messages.
    void end_orphaned_full_screen();
    void write_surface_values(Marshaler& m, const SurfaceState& surface, GuestAddr count, GuestAddr output,
                              bool formats);
    [[nodiscard]] std::optional<SurfaceState> surface_for_device(u64 surface, GuestAddr physical);
    void enumerate_surface_values(Marshaler& m, bool formats);
    void write_surface_capabilities(Marshaler& m, const SurfaceState& surface, GuestAddr output);
    void write_memory_requirements(Marshaler& m, GuestAddr output, u64 size, u64 alignment = 256,
                                   u32 type_bits = (1u << kPrivateMemoryType) | (1u << kHostMemoryType));
    void get_memory_requirements2(Marshaler& m, bool image);
    void bind_memory2(Marshaler& m, bool image);
    void record_buffer_write(Marshaler& m, bool fill);
    void write_device_queue(Marshaler& m, u32 family, u32 index, GuestAddr output);
    void acquire_next_image(Marshaler& m, u64 chain, u64 timeout, u64 semaphore, u64 fence, GuestAddr output);
    void write_sparse_image_requirement_count(Marshaler& m, u64 image, GuestAddr count);
    void record_buffer_image_copy(Marshaler& m, bool to_image);
    void record_image_clear(Marshaler& m, bool depth_stencil);
    void write_format_properties(Marshaler& m, u32 format, GuestAddr output) const;
    u32 write_image_format_properties(Marshaler& m, GuestAddr output,
                                      u32 format, u32 type, u32 tiling, u32 usage, u32 flags) const;
    [[nodiscard]] u32 bind_buffer_memory(u64 device, u64 buffer, u64 memory, u64 offset);
    [[nodiscard]] u32 bind_image_memory(u64 device, u64 image, u64 memory, u64 offset);
    [[nodiscard]] std::string backend_device_name() const;
    void resolve_proc_addr(Marshaler& m, bool instance_query);
    [[nodiscard]] GuestAddr physical_device_for_instance(GuestAddr instance);
    [[nodiscard]] bool owns_physical_device(GuestAddr physical_device);
    /// Writes VkPhysicalDeviceLimits fields that Metal can actually answer for.
    void write_backed_limits(Marshaler& m, GuestAddr limits) const;
    void write_physical_device_limits(Marshaler& m, GuestAddr limits) const;
    /// Fills one VkPhysicalDeviceProperties2 chain structure (properties.cpp);
    /// false for a structure type this device does not describe.
    bool write_property_struct(Marshaler& m, GuestAddr node, u32 type, u32 framebuffer_samples) const;
    void write_physical_device_properties(Marshaler& m, GuestAddr props) const;
    void write_physical_device_features(Marshaler& m, GuestAddr features) const;
    void write_feature_struct(Marshaler& m, GuestAddr base,
                              const vulkan_features::FeatureStruct& entry) const;
    void write_physical_device_memory_properties(Marshaler& m,
                                                 GuestAddr props) const;
    void write_queue_family_properties(Marshaler& m, GuestAddr props) const;

    GuestMemory* m_memory{nullptr};
    ThunkRegistry* m_registry{nullptr};
    std::mutex m_instance_mutex;
    std::unordered_map<GuestAddr, InstanceState> m_instances;
    std::unordered_map<u64, SurfaceState> m_surfaces;
    std::function<std::weak_ptr<const void>(GuestAddr)> m_drawable_lifetime;
    std::function<std::optional<std::pair<u32, u32>>(GuestAddr)> m_client_size;
    std::function<std::shared_ptr<void>(GuestAddr)> m_presentation_view;
    dxgi::ExclusiveWindowServices m_exclusive_services;
    dxgi::ExclusiveRegistry* m_exclusive_registry{nullptr};
    std::function<std::optional<ExclusiveDisplay>(u64)> m_exclusive_display;
    u64 m_next_surface_handle{1};

    /// Handles are opaque to the guest, so a monotonic counter is enough and
    /// avoids handing out an address the guest could dereference.
    std::atomic<u64> m_next_handle{0x1000};
    [[nodiscard]] u64 allocate_handle() noexcept { return m_next_handle.fetch_add(1, std::memory_order_relaxed); }

    ::vitreo::graphics::GraphicsBackendDevice* m_backend{nullptr};
    /// Guards every object table below and the queue state, one part each
    /// (state_mutex.hpp). Held shared by the calls that only read the tables
    /// and change one object the app must synchronize itself (Vulkan spec
    /// "Threading Behavior"): memory being mapped, an image being bound. A
    /// command being recorded holds only StateMutex::objects, shared: engines
    /// record one frame on many threads, and nothing the queue does stops
    /// them. Everything that adds or removes objects holds both parts
    /// exclusively, except for the objects of the tables in handle_table.hpp;
    /// what only submits, signals or retires holds StateMutex::queue.
    /// Descriptor sets, their pools, layouts and update templates do not need
    /// it at all (stable_handle_table.hpp), nor does what a set names, while it
    /// has its ShaderResource record.
    mutable StateMutex m_queue_mutex;
    /// Goes up when an object a draw looks up leaves its table (which takes
    /// m_queue_mutex exclusively): with either part held, a pointer into one
    /// of those tables found at the same count is still good.
    u64 m_object_epoch{1};
    diagnostics::wait_trace::Condition<std::condition_variable_any> m_fence_changed{
        diagnostics::wait_trace::Kind::VkQueue};
    std::unordered_map<u64, FenceState> m_fences;
    struct SemaphoreState {
        u64 device{0};
        /// Binary: signalled once every submitted operation on it has run
        /// (`signaled`), and as the queued operations will leave it
        /// (`pending`, what a new submission is validated against).
        bool signaled{false};
        bool pending{false};
        /// VK_SEMAPHORE_TYPE_TIMELINE: the counter, and the largest value a
        /// queued signal will set.
        bool timeline{false};
        u64 value{0};
        u64 pending_value{0};
    };
    /// One vkQueueSubmit (or a fence-only submission), run in order by the
    /// queue worker (queue.cpp).
    struct QueueWork {
        u64 device{0};
        std::vector<std::shared_ptr<::vitreo::graphics::BackendCommandList>> lists;
        std::vector<u64> commands;
        /// What each of `commands` had recorded.
        std::vector<std::shared_ptr<const Recording>> recordings;
        /// Those of the recordings' buffer uses that may touch query results:
        /// recordings[command]->buffers[at], as GPU addresses. In order.
        struct ResultUse {
            usize command;
            usize at;
            u64 begin, end;
        };
        std::vector<ResultUse> result_uses;
        std::vector<std::pair<u64, bool>> binary;
        std::vector<std::pair<u64, u64>> timeline_waits, timeline_signals;
        u64 fence{0};
        /// A vkQueuePresentKHR: the images it presents, given back to
        /// vkAcquireNextImageKHR once the GPU has run the present. `texture`
        /// is null where the call already reported a failure.
        struct Present {
            std::shared_ptr<SwapchainState> chain;
            u32 index;
            ::vitreo::graphics::BackendTexture2D* texture;
        };
        std::vector<Present> presented;
    };
    std::deque<QueueWork> m_queue_work;
    std::thread m_queue_thread;
    bool m_queue_stop{false};
    /// Queue operations (submissions and presents) queued, handed to the
    /// backend in queue order (`submitted`), and retired once the GPU has
    /// completed them, in the same order.
    u64 m_queue_enqueued{0}, m_queue_submitted{0}, m_queue_retired{0};
    /// Operations the backend is running, oldest first, with the completion
    /// that says when the GPU has finished each (null: already finished).
    struct InFlight {
        QueueWork work;
        std::shared_ptr<::vitreo::graphics::GpuCompletion> completion;
        bool success{true};
        /// Points inside the operation where the GPU stops for the host: once
        /// `completion` is done, the completion operations up to `ops_end` of
        /// commands[command] (and all of the commands before it) run, then
        /// m_split_fence reaches `release` and the GPU goes on.
        struct Stop {
            std::shared_ptr<::vitreo::graphics::GpuCompletion> completion;
            usize command{0};
            usize ops_end{0};
            u64 release{0};
        };
        std::vector<Stop> stops;
        /// CommandBufferState_::ops_use_gpu of any of its command buffers.
        bool ops_use_gpu{false};
    };
    std::deque<InFlight> m_in_flight;
    bool m_retiring_held_for_test{false};
    std::unique_ptr<::vitreo::graphics::BackendFence> m_split_fence;
    u64 m_split_value{0};
    /// Query results the host has yet to write, of work already handed to the
    /// backend. Queue worker only.
    struct UnwrittenResults {
        ResultCopy copy;
        u64 operation;  ///< Written once m_queue_retired reaches it.
    };
    std::vector<UnwrittenResults> m_unwritten_results;
    /// Hands the lists to the backend in queue order without waiting for the
    /// GPU. Before the first command that may use query results the host has
    /// yet to write, the GPU waits until the retirer has written them
    /// (InFlight::Stop). Called and returns with `lock` held. False when
    /// nothing was submitted and the work must run through run_split_serially.
    bool submit_lists(QueueLock& lock, QueueWork& work);
    void run_split_serially(QueueLock& lock, QueueWork& work, bool success);
    /// Runs the completion operations of `work` from `from` up to operation
    /// `ops_end` of commands[command]; `from` moves past them.
    struct OpCursor { usize command{0}, op{0}; };
    void run_completion_ops(const QueueWork& work, OpCursor& from, usize command, usize ops_end);
    std::thread m_retire_thread;
    bool m_queue_worker_done{false};
    void queue_worker();
    /// Waits for each in-flight operation's GPU completion, in order, and
    /// retires it (retire_queue_work).
    void queue_retirer();
    /// The host side of an operation whose completion operations have run:
    /// semaphore signals, the fence, command-buffer and swapchain-image
    /// states. Called with StateMutex::queue held exclusively.
    void retire_queue_work(QueueWork& work, bool success);
    /// Image layouts are host tracking of the recorded transitions, in queue
    /// order: later submissions and presents are validated against them as
    /// soon as the work is in the backend's queue.
    void apply_image_layouts(const QueueWork& work, const std::function<void()>& breathe);
    /// Queues an operation the caller has already handed to the backend.
    /// Appends to the queue and wakes the worker. With StateMutex::queue held exclusively.
    void enqueue_work(QueueWork&& work);
    /// Counts the sets @p work recorded as in use, or no longer in use. Takes
    /// no lock: a frame records thousands of sets.
    static void track_submission(const QueueWork& work, bool pending);
    /// Worker thread: hands a vkQueuePresentKHR to the backend.
    void run_present(QueueLock& lock, QueueWork&& work, bool success);
    void push_in_flight(QueueWork&& work, std::shared_ptr<::vitreo::graphics::GpuCompletion> completion,
                        bool success, std::vector<InFlight::Stop> stops = {});
    /// Blocks (releasing `lock`, of m_queue_mutex or its queue part) until
    /// every queued operation has retired.
    template <class Lock>
    void wait_queue_idle(Lock& lock) {
        m_fence_changed.wait(lock, [this] { return m_queue_retired == m_queue_enqueued; });
    }
    /// Blocks (releasing `lock`) until every queued operation has been
    /// handed to the backend: later backend work runs after it.
    void wait_queue_submitted(std::unique_lock<StateMutex>& lock);
    struct EventState {
        u64 device{0};
        bool signaled{false};
    };
    std::unordered_map<u64, EventState> m_events;
    struct QuerySlot {
        bool available{false};
        u64 value{0};
        StatisticValues statistics{};
    };
    struct QueryPoolState {
        u64 device{0};
        u32 type{0};
        std::vector<QuerySlot> queries;
        /// VK_QUERY_TYPE_PIPELINE_STATISTICS: VkQueryPoolCreateInfo::pipelineStatistics.
        u32 statistics{0};
    };
    std::unordered_map<u64, QueryPoolState> m_query_pools;
    /// vkCmdBeginQuery / vkCmdEndQuery of a pipeline-statistics pool
    /// (statistics.cpp); a refused call sets recording_failed.
    void begin_statistics_query(CommandBufferState_& state, u64 pool, const QueryPoolState& pool_state, u32 query,
                                u32 flags);
    void end_statistics_query(CommandBufferState_& state);
    /// Pipeline and event barriers (sync.cpp): validates every barrier and
    /// records layout transitions and backend ordering.
    void record_event_op(Marshaler& m, bool set);
    /// VkPipelineStageFlags as GraphicsBackendDevice::kStage*: the first
    /// (@p source) or second synchronization scope of a dependency.
    [[nodiscard]] static u32 backend_stages(u32 stages, bool source);
    /// Ends the recording's list as a segment whose last operation is `copy`
    /// and goes on in a new one.
    bool close_segment(CommandBufferState_& state, ResultCopy copy);
    [[nodiscard]] bool record_barriers(Marshaler& m, CommandBufferState_& state, u32 src_stages, u32 dst_stages,
                                       u32 dependency_flags, usize first_arg);
    std::unordered_map<u64, SemaphoreState> m_semaphores;
    std::unordered_map<u64, std::shared_ptr<SwapchainState>> m_swapchains;
    std::unordered_map<u64, DeviceState> m_devices;
    std::unordered_map<u64, CommandPoolState> m_command_pools;
    std::unordered_map<u64, CommandBufferState_> m_command_buffers;
    std::unordered_map<u64, MemoryAllocation> m_allocations;
    /// Guards every MemoryAllocation::buffers while m_queue_mutex is held shared.
    mutable SpinRwLock m_bound_buffers_lock;
    /// Destinations of query-result copies (result_buffer). Guarded by
    /// m_bound_buffers_lock.
    std::vector<std::shared_ptr<ResultBuffer>> m_result_buffers;
    LayeredHandleTable<BufferState> m_buffers;
    LayeredHandleTable<ImageState> m_images;
    LayeredHandleTable<ImageViewState> m_image_views;
    /// Guards every ImageState::views while m_queue_mutex is held shared.
    SpinRwLock m_view_lists_lock;
    /// Destroyed objects taken out of their tables. Their own release (Metal
    /// textures) is slow: let it happen without m_queue_mutex.
    struct Graveyard {
        std::vector<LayeredHandleTable<BufferState>::node_type> buffers;
        std::vector<LayeredHandleTable<BufferViewState>::node_type> buffer_views;
        std::vector<LayeredHandleTable<ImageState>::node_type> images;
        std::vector<LayeredHandleTable<ImageViewState>::node_type> image_views;
        [[nodiscard]] bool empty() const {
            return buffers.empty() && buffer_views.empty() && images.empty() && image_views.empty();
        }
    };
    /// Files the objects created, and moves those destroyed to @p dead, since
    /// the last call (LayeredHandleTable). With m_queue_mutex held exclusively.
    void settle_objects(Graveyard& dead);
    /// Whether settle_objects has anything to do. With StateMutex::queue held
    /// exclusively.
    [[nodiscard]] bool objects_unsettled() const {
        return m_buffers.unsettled() || m_buffer_views.unsettled() || m_images.unsettled() || m_image_views.unsettled();
    }
    template <typename Table>
    [[nodiscard]] usize settled_size(Table& table);
    std::unordered_map<u64, RenderPassState> m_render_passes;
    std::unordered_map<u64, ShaderModuleState> m_shader_modules;
    std::unordered_map<u64, std::shared_ptr<const PipelineLayoutState>> m_pipeline_layouts;
    /// Every living LayoutPrefix, and some that no longer live, by the prefix
    /// it goes on from and the set it adds, or by its ranges (offset, size,
    /// stages) when it is the first.
    using LayoutPrefixKey = std::tuple<const LayoutPrefix*, const SetLayout*, std::vector<std::array<u32, 3>>>;
    std::map<LayoutPrefixKey, std::weak_ptr<const LayoutPrefix>> m_layout_prefixes;
    usize m_layout_prefix_limit{64};  ///< How many until the dead ones are removed.
    std::unordered_map<u64, PipelineState> m_pipelines;
    std::unordered_map<u64, PipelineCacheState> m_pipeline_caches;
    std::unordered_map<u64, FramebufferState> m_framebuffers;
    std::unordered_map<u64, SamplerState> m_samplers;

    /// Where to start scanning for a free guest range to map an allocation
    /// into. Advanced past contended gaps so a retry does not rescan the same
    /// occupied range.
    std::atomic<GuestAddr> m_next_map_hint{0x30000000};
};

/// Create vulkan-1.dll exports backed by the manager.
DllExports create_vulkan_thunks(VulkanManager& mgr);

} // namespace vitreo::winapi::vulkan
