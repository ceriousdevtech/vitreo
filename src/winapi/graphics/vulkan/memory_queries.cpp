// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <cstring>

/// @file memory_queries.cpp
/// @brief Buffer device addresses, opaque capture addresses and memory commitment.
///
/// Contract: Vulkan spec vkGetBufferDeviceAddress,
/// vkGetBufferOpaqueCaptureAddress, vkGetDeviceMemoryOpaqueCaptureAddress and
/// vkGetDeviceMemoryCommitment.

namespace vitreo::winapi::inline vulkan {
namespace {
namespace l = vulkan_instance_layout;
using vulkan_args::read_handle64;
} // namespace

void VulkanManager::impl_vkGetBufferDeviceAddress(Marshaler& m) {
    // VkDeviceAddress vkGetBufferDeviceAddress(VkDevice, const VkBufferDeviceAddressInfo*)
    const GuestAddr info = m.arg_ptr(1);
    const bool wide = m.cpu_is_64bit();
    m.set_return_i64(0);
    if (!info) return;
    const auto type = m.memory().read_u32(info + l::BufferDeviceAddressInfo_sType(wide));
    const auto handle = m.memory().read_u64(info + l::BufferDeviceAddressInfo_buffer(wide));
    if (!type || !handle || type.value() != l::BufferDeviceAddressInfo_type) return;
    std::shared_lock lock(m_queue_mutex);
    const auto device = m_devices.find(m.arg_ptr(0));
    const auto buffer = m_buffers.find(handle.value());
    // VUID-vkGetBufferDeviceAddress-bufferDeviceAddress-03324,
    // VUID-VkBufferDeviceAddressInfo-buffer-02600/-02601: bound, with
    // SHADER_DEVICE_ADDRESS usage.
    if (device == m_devices.end() || !device->second.buffer_device_address || buffer == m_buffers.end() ||
        buffer->second.device != device->first || !buffer->second.bound ||
        !(buffer->second.usage & l::buffer_device_address_usage)) return;
    const auto memory = m_allocations.find(buffer->second.bound_memory);
    if (memory == m_allocations.end() || !memory->second.heap || !memory->second.heap->buffer()) return;
    const u64 base = memory->second.heap->buffer()->device_address();
    if (!base) return;
    note_shader_visible(*buffer->second.record);
    m.set_return_i64(base + buffer->second.bound_offset);
}

void VulkanManager::impl_vkGetBufferOpaqueCaptureAddress(Marshaler& m) {
    // uint64_t vkGetBufferOpaqueCaptureAddress(VkDevice, const VkBufferDeviceAddressInfo*):
    // without bufferDeviceAddressCaptureReplay the address carries no
    // replay meaning; 0 is "no capture address".
    m.set_return_i64(0);
}

void VulkanManager::impl_vkGetDeviceMemoryOpaqueCaptureAddress(Marshaler& m) {
    // uint64_t vkGetDeviceMemoryOpaqueCaptureAddress(VkDevice,
    //     const VkDeviceMemoryOpaqueCaptureAddressInfo*): as above.
    m.set_return_i64(0);
}

void VulkanManager::impl_vkGetDeviceMemoryCommitment(Marshaler& m) {
    // void vkGetDeviceMemoryCommitment(VkDevice, VkDeviceMemory, VkDeviceSize*)
    usize index = 1;
    const u64 handle = read_handle64(m, index);
    const GuestAddr output = m.arg_ptr(index);
    std::shared_lock lock(m_queue_mutex);
    const auto memory = m_allocations.find(handle);
    if (!output || memory == m_allocations.end() || memory->second.device != m.arg_ptr(0)) return;
    // No memory type is lazily allocated: every byte is committed.
    (void)m.write_u64(output, memory->second.size);
}

} // namespace vitreo::winapi::vulkan
