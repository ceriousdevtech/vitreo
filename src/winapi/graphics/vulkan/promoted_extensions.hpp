// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <vitreo/common.hpp>

#include <string_view>

/// @file promoted_extensions.hpp
/// @brief Extensions promoted to Vulkan 1.1/1.2 that this device implements
/// through its core functionality, and their command aliases.
///
/// Vulkan spec "Promotions": an extension promoted to core keeps its name, its
/// structures (same sType values) and its commands, which alias the core
/// commands. A guest written against Vulkan 1.0/1.1 enables the extension and
/// calls the suffixed names; each resolves to the core implementation. Spec
/// versions come from vulkan_core.h (generated constants). Promoted extensions
/// whose functionality is not implemented (VK_KHR_variable_pointers,
/// VK_KHR_sampler_ycbcr_conversion, VK_KHR_shader_draw_parameters,
/// VK_KHR_shader_atomic_int64, VK_KHR_shader_subgroup_extended_types,
/// VK_KHR_vulkan_memory_model, VK_EXT_descriptor_indexing,
/// VK_EXT_sampler_filter_minmax, the external memory/fence/semaphore
/// extensions and VK_KHR_device_group, whose surface commands are absent) are
/// not listed.

namespace vitreo::winapi::vulkan_extensions {

namespace l = vulkan_instance_layout;

struct Extension {
    std::string_view name;
    u32 spec;
};

inline constexpr Extension kPromotedDevice[]{
    {"VK_KHR_16bit_storage", l::ext16bit_storage_spec},
    {"VK_KHR_descriptor_update_template", l::descriptor_update_template_spec},
    {"VK_KHR_maintenance1", l::maintenance1_spec},
    {"VK_KHR_maintenance3", l::maintenance3_spec},
    {"VK_KHR_multiview", l::multiview_spec},
    {"VK_KHR_relaxed_block_layout", l::relaxed_block_layout_spec},
    {"VK_KHR_storage_buffer_storage_class", l::storage_buffer_class_spec},
    {"VK_KHR_8bit_storage", l::ext8bit_storage_spec},
    {"VK_KHR_buffer_device_address", l::buffer_device_address_spec},
    {"VK_KHR_create_renderpass2", l::create_renderpass2_spec},
    {"VK_KHR_depth_stencil_resolve", l::depth_stencil_resolve_spec},
    {"VK_KHR_draw_indirect_count", l::draw_indirect_count_spec},
    {"VK_KHR_driver_properties", l::driver_properties_spec},
    {"VK_KHR_image_format_list", l::image_format_list_spec},
    {"VK_KHR_imageless_framebuffer", l::imageless_framebuffer_spec},
    {"VK_KHR_sampler_mirror_clamp_to_edge", l::mirror_clamp_spec},
    {"VK_KHR_separate_depth_stencil_layouts", l::separate_depth_stencil_layouts_spec},
    {"VK_KHR_shader_float16_int8", l::float16_int8_spec},
    {"VK_KHR_shader_float_controls", l::float_controls_spec},
    {"VK_KHR_spirv_1_4", l::spirv_1_4_spec},
    {"VK_KHR_timeline_semaphore", l::timeline_semaphore_spec},
    {"VK_KHR_uniform_buffer_standard_layout", l::ubo_standard_layout_spec},
    {"VK_EXT_host_query_reset", l::host_query_reset_spec},
    {"VK_EXT_separate_stencil_usage", l::separate_stencil_usage_spec},
    {"VK_EXT_shader_viewport_index_layer", l::viewport_index_layer_spec},
};

struct Alias {
    std::string_view alias;
    std::string_view core;
    std::string_view extension;
    bool device_level;
};

inline constexpr Alias kAliases[]{
    {"vkCreateDescriptorUpdateTemplateKHR", "vkCreateDescriptorUpdateTemplate", "VK_KHR_descriptor_update_template", true},
    {"vkDestroyDescriptorUpdateTemplateKHR", "vkDestroyDescriptorUpdateTemplate", "VK_KHR_descriptor_update_template", true},
    {"vkUpdateDescriptorSetWithTemplateKHR", "vkUpdateDescriptorSetWithTemplate", "VK_KHR_descriptor_update_template", true},
    {"vkTrimCommandPoolKHR", "vkTrimCommandPool", "VK_KHR_maintenance1", true},
    {"vkGetDescriptorSetLayoutSupportKHR", "vkGetDescriptorSetLayoutSupport", "VK_KHR_maintenance3", true},
    {"vkGetBufferDeviceAddressKHR", "vkGetBufferDeviceAddress", "VK_KHR_buffer_device_address", true},
    {"vkGetBufferOpaqueCaptureAddressKHR", "vkGetBufferOpaqueCaptureAddress", "VK_KHR_buffer_device_address", true},
    {"vkGetDeviceMemoryOpaqueCaptureAddressKHR", "vkGetDeviceMemoryOpaqueCaptureAddress", "VK_KHR_buffer_device_address", true},
    {"vkCreateRenderPass2KHR", "vkCreateRenderPass2", "VK_KHR_create_renderpass2", true},
    {"vkCmdBeginRenderPass2KHR", "vkCmdBeginRenderPass2", "VK_KHR_create_renderpass2", true},
    {"vkCmdNextSubpass2KHR", "vkCmdNextSubpass2", "VK_KHR_create_renderpass2", true},
    {"vkCmdEndRenderPass2KHR", "vkCmdEndRenderPass2", "VK_KHR_create_renderpass2", true},
    {"vkCmdDrawIndirectCountKHR", "vkCmdDrawIndirectCount", "VK_KHR_draw_indirect_count", true},
    {"vkCmdDrawIndexedIndirectCountKHR", "vkCmdDrawIndexedIndirectCount", "VK_KHR_draw_indirect_count", true},
    {"vkGetSemaphoreCounterValueKHR", "vkGetSemaphoreCounterValue", "VK_KHR_timeline_semaphore", true},
    {"vkWaitSemaphoresKHR", "vkWaitSemaphores", "VK_KHR_timeline_semaphore", true},
    {"vkSignalSemaphoreKHR", "vkSignalSemaphore", "VK_KHR_timeline_semaphore", true},
    {"vkResetQueryPoolEXT", "vkResetQueryPool", "VK_EXT_host_query_reset", true},
    {"vkEnumeratePhysicalDeviceGroupsKHR", "vkEnumeratePhysicalDeviceGroups", "VK_KHR_device_group_creation", false},
};

[[nodiscard]] constexpr const Alias* find_alias(std::string_view name) {
    for (const auto& alias : kAliases) {
        if (alias.alias == name) return &alias;
    }
    return nullptr;
}

[[nodiscard]] constexpr bool promoted_device_extension(std::string_view name) {
    for (const auto& extension : kPromotedDevice) {
        if (extension.name == name) return true;
    }
    return false;
}

} // namespace vitreo::winapi::vulkan_extensions
