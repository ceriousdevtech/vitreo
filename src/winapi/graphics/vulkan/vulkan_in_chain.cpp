// SPDX-License-Identifier: LGPL-2.1-only

/// @file vulkan_in_chain.cpp
/// @brief The in-chain classes of the Vulkan commands (see vulkan_in_chain.hpp).

#include "winapi/graphics/vulkan/vulkan_in_chain.hpp"

#include <algorithm>
#include <array>

namespace vitreo::winapi::inline vulkan {

namespace {

/// Besides the vkCmd commands: what a frame calls per command buffer, per
/// descriptor set, or in a loop until the GPU is done.
constexpr std::array<std::string_view, 21> kPerFrame{
    // Command Buffers
    "vkBeginCommandBuffer",
    "vkEndCommandBuffer",
    "vkResetCommandBuffer",
    "vkResetCommandPool",
    // Resource Descriptors
    "vkAllocateDescriptorSets",
    "vkFreeDescriptorSets",
    "vkResetDescriptorPool",
    "vkUpdateDescriptorSets",
    "vkUpdateDescriptorSetWithTemplate",
    "vkGetBufferDeviceAddress",
    // Synchronization and Cache Control
    "vkGetFenceStatus",
    "vkResetFences",
    "vkGetEventStatus",
    "vkSetEvent",
    "vkResetEvent",
    "vkGetSemaphoreCounterValue",
    "vkSignalSemaphore",
    // Queries
    "vkGetQueryPoolResults",
    "vkResetQueryPool",
    // Memory Allocation: a cache operation on memory that stays mapped
    "vkFlushMappedMemoryRanges",
    "vkInvalidateMappedMemoryRanges",
};

}  // namespace

InChainClass command_in_chain_class(std::string_view command) noexcept {
    // Exactly the commands recorded into a command buffer begin with vkCmd.
    // They write to it and return nothing.
    const bool recorded = command.starts_with("vkCmd");
    const bool per_frame = std::ranges::find(kPerFrame, command) != kPerFrame.end();
    return recorded || per_frame ? InChainClass::A : InChainClass::None;
}

bool command_is_brief(std::string_view command) noexcept {
    static constexpr std::array<std::string_view, 8> kBrief{
        "vkBeginCommandBuffer",
        "vkEndCommandBuffer",
        "vkResetCommandBuffer",
        "vkAllocateDescriptorSets",
        "vkFreeDescriptorSets",
        "vkResetDescriptorPool",
        "vkUpdateDescriptorSets",
        "vkUpdateDescriptorSetWithTemplate",
    };
    return command.starts_with("vkCmd") || std::ranges::find(kBrief, command) != kBrief.end();
}

void apply_in_chain_classes(DllExports& exports, std::string_view internal_prefix) noexcept {
    for (ExportEntry& entry : exports.entries) {
        std::string_view name = entry.name;
        if (name.starts_with(internal_prefix)) name.remove_prefix(internal_prefix.size());
        entry.in_chain = command_in_chain_class(name);
        entry.brief = command_is_brief(name);
    }
}

}  // namespace vitreo::winapi::vulkan
