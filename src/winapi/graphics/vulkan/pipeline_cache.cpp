// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <cstring>

/// @file pipeline_cache.cpp
/// @brief Pipeline-cache data: vkGetPipelineCacheData and vkMergePipelineCaches.
///
/// Contract: Vulkan spec "Pipeline Cache" (vkGetPipelineCacheData with the
/// VkPipelineCacheHeaderVersionOne header, vkMergePipelineCaches).
///
/// Pipelines compile at creation (MSL from SPIR-V each time), so a cache's
/// data is its header alone and merging adds nothing.

namespace vitreo::winapi::inline vulkan {
namespace {
namespace l = vulkan_instance_layout;
using vulkan_args::read_handle64;

constexpr u32 kCacheHeaderBytes = 32;  // VkPipelineCacheHeaderVersionOne
constexpr u32 kCacheHeaderVersionOne = 1;
} // namespace

std::array<u8, 16> VulkanManager::pipeline_cache_uuid() {
    // Stable per Vitreo pipeline-cache format (bumped when it changes).
    static constexpr std::array<u8, 16> kUuid{'V', 'i', 't', 'r', 'e', 'o', '-', 'p',
                                              'c', 'a', 'c', 'h', 'e', '-', '0', '1'};
    return kUuid;
}

void VulkanManager::impl_vkGetPipelineCacheData(Marshaler& m) {
    // VkResult vkGetPipelineCacheData(VkDevice, VkPipelineCache, size_t* pDataSize, void* pData)
    usize index = 1;
    const u64 cache = read_handle64(m, index);
    const GuestAddr size_at = m.arg_ptr(index++);
    const GuestAddr data = m.arg_ptr(index);
    const bool wide = m.cpu_is_64bit();
    std::lock_guard lock(m_queue_mutex);
    m.set_return(l::validation_failed);
    const auto it = m_pipeline_caches.find(cache);
    if (it == m_pipeline_caches.end() || it->second.device != m.arg_ptr(0) || !size_at) return;
    const auto write_size = [&](u64 value) {
        return wide ? m.write_u64(size_at, value).is_ok() : m.write_u32(size_at, static_cast<u32>(value)).is_ok();
    };
    if (!data) {
        if (write_size(kCacheHeaderBytes)) m.set_return(VK_SUCCESS);
        return;
    }
    const u64 capacity = wide ? m.memory().read_u64(size_at).value_or(0) : m.memory().read_u32(size_at).value_or(0);
    // "If pDataSize is less than what is necessary to store this header,
    // nothing will be written to pData and zero will be written to pDataSize."
    if (capacity < kCacheHeaderBytes) {
        if (write_size(0)) m.set_return(l::incomplete);
        return;
    }
    // The vendorID / deviceID VkPhysicalDeviceProperties reports.
    const auto identity = display_device_identity::resolved_pci_identity();
    std::array<u8, kCacheHeaderBytes> header{};
    const u32 fields[4] = {kCacheHeaderBytes, kCacheHeaderVersionOne,
                           identity.vendor_id != 0 ? identity.vendor_id : VK_VENDOR_ID_APPLE,
                           identity.device_id};
    std::memcpy(header.data(), fields, sizeof(fields));
    const auto uuid = pipeline_cache_uuid();
    std::memcpy(header.data() + 16, uuid.data(), uuid.size());
    if (m.memory().write_bytes(data, reinterpret_cast<const Byte*>(header.data()), header.size()).is_err() ||
        !write_size(kCacheHeaderBytes)) return;
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkMergePipelineCaches(Marshaler& m) {
    // VkResult vkMergePipelineCaches(VkDevice, VkPipelineCache dstCache, uint32_t, const VkPipelineCache*)
    usize index = 1;
    const u64 destination = read_handle64(m, index);
    const u32 count = m.arg32(index++);
    const GuestAddr sources = m.arg_ptr(index);
    std::lock_guard lock(m_queue_mutex);
    m.set_return(l::validation_failed);
    const u64 device = m.arg_ptr(0);
    const auto dst = m_pipeline_caches.find(destination);
    if (dst == m_pipeline_caches.end() || dst->second.device != device || !count || !sources) return;
    for (u32 i = 0; i < count; ++i) {
        const auto source = m.memory().read_u64(sources + u64{i} * 8);
        // VUID-vkMergePipelineCaches-dstCache-00770: not the destination.
        if (!source || source.value() == destination) return;
        const auto src = m_pipeline_caches.find(source.value());
        if (src == m_pipeline_caches.end() || src->second.device != device) return;
    }
    m.set_return(VK_SUCCESS);
}


} // namespace vitreo::winapi::vulkan
