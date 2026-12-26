// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <cstring>

/// @file device_group.cpp
/// @brief Device-group commands for a group of one device.
///
/// Contract: Vulkan spec vkGetDeviceGroupPeerMemoryFeatures and
/// vkCmdSetDeviceMask.

namespace vitreo::winapi::inline vulkan {

void VulkanManager::impl_vkGetDeviceGroupPeerMemoryFeatures(Marshaler& m) {
    // void vkGetDeviceGroupPeerMemoryFeatures(VkDevice, uint32_t heapIndex,
    //     uint32_t localDeviceIndex, uint32_t remoteDeviceIndex, VkPeerMemoryFeatureFlags*)
    // A group of one device has no peer (VUID-...-localDeviceIndex-00692
    // needs two devices); nothing is supported between them.
    const GuestAddr output = m.arg_ptr(4);
    if (output) (void)m.write_u32(output, 0);
}

void VulkanManager::impl_vkCmdSetDeviceMask(Marshaler& m) {
    // void vkCmdSetDeviceMask(VkCommandBuffer, uint32_t deviceMask)
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording) return;
    // VUID-vkCmdSetDeviceMask-deviceMask-00108/-00110: device 0 only.
    if (m.arg32(1) != 1) command->second.recording_failed = true;
}

} // namespace vitreo::winapi::vulkan
