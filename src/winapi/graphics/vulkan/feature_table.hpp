// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <vitreo/common.hpp>

#include <array>
#include <initializer_list>

/// @file feature_table.hpp
/// @brief The VkBool32 feature structures this device reports and accepts.
///
/// vkGetPhysicalDeviceFeatures(2) writes VK_TRUE exactly for the members in
/// `supported`, and vkCreateDevice refuses with VK_ERROR_FEATURE_NOT_PRESENT
/// any other member set to VK_TRUE (Vulkan spec, "Features"). One table feeds
/// both so a feature cannot be reported without being accepted, or the other
/// way round. Members are named by their generated SDK offsets.
///
/// Each supported member is backed by the implementation: robust buffer
/// access by the SPIR-V bounds pass; the blend, depth, viewport, indirect and
/// query members by pipelines.cpp / draws.cpp / sync.cpp; the storage-format
/// and descriptor-indexing-by-dynamic-index members by argument buffers;
/// 8/16-bit storage and arithmetic, int64, clip distances and minimum-LOD by
/// SPIRV-Cross's MSL; timeline semaphores by queue.cpp; buffer device
/// addresses by Metal GPU addresses (memory_queries.cpp); geometry shaders
/// (and their point size) by the three-pass emulation (geometry.cpp,
/// graphics/shaders/spirv_geometry_stage.hpp); tessellation shaders by
/// tessellation.cpp and graphics/shaders/spirv_tessellation_stage.hpp; depth
/// bounds by the fragment shader (graphics/shaders/spirv_depth_bounds.hpp).
/// Members left out are not implemented: sample-rate shading,
/// logic ops, wide lines, non-fill polygon modes, alpha-to-one,
/// pipeline statistics, vertex-stage stores, cull distances, float64,
/// sparse resources, inherited queries, multiview in geometry/tessellation, variable pointers,
/// protected memory, Y'CbCr conversion, draw parameters, int64 atomics,
/// descriptor indexing, min/max filtering, subgroup extended types and the
/// Vulkan memory model. Imageless framebuffers are renderpass.cpp's.

namespace vitreo::winapi::vulkan_features {

namespace layout = vulkan_instance_layout;

struct FeatureStruct {
    u32 type{0};                 ///< sType; 0 for VkPhysicalDeviceFeatures itself.
    layout::Offset first{0, 0};  ///< Offset of the first VkBool32 member.
    layout::Offset size{0, 0};   ///< sizeof the structure.
    std::array<layout::Offset, 40> supported{};
    usize supported_count{0};
};

constexpr FeatureStruct make(u32 type, layout::Offset first, layout::Offset size,
                             std::initializer_list<layout::Offset> supported) {
    FeatureStruct entry{type, first, size, {}, 0};
    for (const auto offset : supported) entry.supported[entry.supported_count++] = offset;
    return entry;
}

#define VK_FEATURE(structure, member) layout::PhysicalDevice##structure##_##member

inline constexpr FeatureStruct core = make(
    0, VK_FEATURE(Features, robustBufferAccess), layout::PhysicalDeviceFeatures_size,
    {VK_FEATURE(Features, robustBufferAccess), VK_FEATURE(Features, fullDrawIndexUint32),
     VK_FEATURE(Features, imageCubeArray), VK_FEATURE(Features, independentBlend),
     VK_FEATURE(Features, geometryShader), VK_FEATURE(Features, tessellationShader),
     VK_FEATURE(Features, shaderTessellationAndGeometryPointSize),
     VK_FEATURE(Features, depthBounds),
     VK_FEATURE(Features, dualSrcBlend), VK_FEATURE(Features, multiDrawIndirect),
     VK_FEATURE(Features, drawIndirectFirstInstance), VK_FEATURE(Features, depthClamp),
     VK_FEATURE(Features, depthBiasClamp), VK_FEATURE(Features, largePoints),
     VK_FEATURE(Features, multiViewport), VK_FEATURE(Features, samplerAnisotropy),
     VK_FEATURE(Features, textureCompressionETC2), VK_FEATURE(Features, textureCompressionASTC_LDR),
     VK_FEATURE(Features, textureCompressionBC), VK_FEATURE(Features, occlusionQueryPrecise),
     VK_FEATURE(Features, pipelineStatisticsQuery), VK_FEATURE(Features, fragmentStoresAndAtomics), VK_FEATURE(Features, shaderImageGatherExtended),
     VK_FEATURE(Features, shaderStorageImageExtendedFormats),
     VK_FEATURE(Features, shaderStorageImageReadWithoutFormat),
     VK_FEATURE(Features, shaderStorageImageWriteWithoutFormat),
     VK_FEATURE(Features, shaderUniformBufferArrayDynamicIndexing),
     VK_FEATURE(Features, shaderSampledImageArrayDynamicIndexing),
     VK_FEATURE(Features, shaderStorageBufferArrayDynamicIndexing),
     VK_FEATURE(Features, shaderStorageImageArrayDynamicIndexing), VK_FEATURE(Features, shaderClipDistance),
     VK_FEATURE(Features, shaderCullDistance),
     VK_FEATURE(Features, shaderInt64), VK_FEATURE(Features, shaderInt16),
     VK_FEATURE(Features, shaderResourceMinLod), VK_FEATURE(Features, variableMultisampleRate)});

/// A promoted structure whose members are all VkBool32 after sType/pNext.
#define VK_PROMOTED(type, structure, first, ...) \
    make(layout::type, VK_FEATURE(structure, first), layout::PhysicalDevice##structure##_size, {__VA_ARGS__})

inline constexpr std::array chained{
    VK_PROMOTED(ScalarBlockLayoutFeatures_type, ScalarBlockLayoutFeatures, scalarBlockLayout,
                VK_FEATURE(ScalarBlockLayoutFeatures, scalarBlockLayout)),
    VK_PROMOTED(UniformBufferStandardLayoutFeatures_type, UniformBufferStandardLayoutFeatures,
                uniformBufferStandardLayout,
                VK_FEATURE(UniformBufferStandardLayoutFeatures, uniformBufferStandardLayout)),
    VK_PROMOTED(Storage16BitFeatures_type, 16BitStorageFeatures, storageBuffer16BitAccess,
                VK_FEATURE(16BitStorageFeatures, storageBuffer16BitAccess),
                VK_FEATURE(16BitStorageFeatures, uniformAndStorageBuffer16BitAccess),
                VK_FEATURE(16BitStorageFeatures, storagePushConstant16)),
    VK_PROMOTED(MultiviewFeatures_type, MultiviewFeatures, multiview, VK_FEATURE(MultiviewFeatures, multiview)),
    VK_PROMOTED(VariablePointersFeatures_type, VariablePointersFeatures, variablePointersStorageBuffer),
    VK_PROMOTED(ProtectedMemoryFeatures_type, ProtectedMemoryFeatures, protectedMemory),
    VK_PROMOTED(SamplerYcbcrFeatures_type, SamplerYcbcrConversionFeatures, samplerYcbcrConversion),
    VK_PROMOTED(ShaderDrawParametersFeatures_type, ShaderDrawParametersFeatures, shaderDrawParameters),
    VK_PROMOTED(Storage8BitFeatures_type, 8BitStorageFeatures, storageBuffer8BitAccess,
                VK_FEATURE(8BitStorageFeatures, storageBuffer8BitAccess),
                VK_FEATURE(8BitStorageFeatures, uniformAndStorageBuffer8BitAccess),
                VK_FEATURE(8BitStorageFeatures, storagePushConstant8)),
    VK_PROMOTED(ShaderAtomicInt64Features_type, ShaderAtomicInt64Features, shaderBufferInt64Atomics),
    VK_PROMOTED(ShaderFloat16Int8Features_type, ShaderFloat16Int8Features, shaderFloat16,
                VK_FEATURE(ShaderFloat16Int8Features, shaderFloat16),
                VK_FEATURE(ShaderFloat16Int8Features, shaderInt8)),
    VK_PROMOTED(DescriptorIndexingFeatures_type, DescriptorIndexingFeatures,
                shaderInputAttachmentArrayDynamicIndexing),
    VK_PROMOTED(ImagelessFramebufferFeatures_type, ImagelessFramebufferFeatures, imagelessFramebuffer,
                VK_FEATURE(ImagelessFramebufferFeatures, imagelessFramebuffer)),
    VK_PROMOTED(SubgroupExtendedTypesFeatures_type, ShaderSubgroupExtendedTypesFeatures,
                shaderSubgroupExtendedTypes),
    VK_PROMOTED(SeparateDepthStencilLayoutsFeatures_type, SeparateDepthStencilLayoutsFeatures,
                separateDepthStencilLayouts,
                VK_FEATURE(SeparateDepthStencilLayoutsFeatures, separateDepthStencilLayouts)),
    VK_PROMOTED(HostQueryResetFeatures_type, HostQueryResetFeatures, hostQueryReset,
                VK_FEATURE(HostQueryResetFeatures, hostQueryReset)),
    VK_PROMOTED(TimelineSemaphoreFeatures_type, TimelineSemaphoreFeatures, timelineSemaphore,
                VK_FEATURE(TimelineSemaphoreFeatures, timelineSemaphore)),
    VK_PROMOTED(BufferDeviceAddressFeatures_type, BufferDeviceAddressFeatures, bufferDeviceAddress,
                VK_FEATURE(BufferDeviceAddressFeatures, bufferDeviceAddress)),
    VK_PROMOTED(VulkanMemoryModelFeatures_type, VulkanMemoryModelFeatures, vulkanMemoryModel),
    VK_PROMOTED(Vulkan11Features_type, Vulkan11Features, storageBuffer16BitAccess,
                VK_FEATURE(Vulkan11Features, storageBuffer16BitAccess),
                VK_FEATURE(Vulkan11Features, uniformAndStorageBuffer16BitAccess),
                VK_FEATURE(Vulkan11Features, storagePushConstant16), VK_FEATURE(Vulkan11Features, multiview)),
    VK_PROMOTED(Vulkan12Features_type, Vulkan12Features, samplerMirrorClampToEdge,
                VK_FEATURE(Vulkan12Features, samplerMirrorClampToEdge),
                VK_FEATURE(Vulkan12Features, drawIndirectCount),
                VK_FEATURE(Vulkan12Features, storageBuffer8BitAccess),
                VK_FEATURE(Vulkan12Features, uniformAndStorageBuffer8BitAccess),
                VK_FEATURE(Vulkan12Features, storagePushConstant8), VK_FEATURE(Vulkan12Features, shaderFloat16),
                VK_FEATURE(Vulkan12Features, shaderInt8), VK_FEATURE(Vulkan12Features, scalarBlockLayout),
                VK_FEATURE(Vulkan12Features, uniformBufferStandardLayout),
                VK_FEATURE(Vulkan12Features, imagelessFramebuffer),
                VK_FEATURE(Vulkan12Features, separateDepthStencilLayouts),
                VK_FEATURE(Vulkan12Features, hostQueryReset), VK_FEATURE(Vulkan12Features, timelineSemaphore),
                VK_FEATURE(Vulkan12Features, bufferDeviceAddress),
                VK_FEATURE(Vulkan12Features, shaderOutputViewportIndex),
                VK_FEATURE(Vulkan12Features, shaderOutputLayer)),
};

#undef VK_PROMOTED

[[nodiscard]] constexpr const FeatureStruct* find(u32 type) {
    for (const auto& entry : chained) {
        if (entry.type == type) return &entry;
    }
    return nullptr;
}

/// One past the last VkBool32 member. x64 structures can carry tail padding
/// after it (VkPhysicalDeviceVulkan12Features: 204 bytes of members, sizeof
/// 208), so the end comes from the member count, which x86 shows unpadded.
[[nodiscard]] constexpr u32 end(const FeatureStruct& entry, bool wide) {
    return entry.first(wide) + (entry.size.x86 - entry.first.x86);
}

[[nodiscard]] constexpr bool supported(const FeatureStruct& entry, u32 offset, bool wide) {
    for (usize i = 0; i < entry.supported_count; ++i) {
        if (entry.supported[i](wide) == offset) return true;
    }
    return false;
}

/// The DeviceState flags an enabled member turns on: (structure type, member
/// offset) -> flag index (FeatureFlag).
enum class FeatureFlag : u8 {
    RobustBufferAccess, IndependentBlend, DualSrcBlend, DepthClamp, DepthBiasClamp, MultiViewport,
    MultiDrawIndirect, OcclusionQueryPrecise, PipelineStatisticsQuery, DrawIndirectCount, SeparateDepthStencilLayouts, HostQueryReset,
    TimelineSemaphore, BufferDeviceAddress, ImagelessFramebuffer, Multiview, GeometryShader, TessellationShader, DepthBounds,
    Count
};
struct FeatureMapping {
    u32 type;
    layout::Offset member;
    FeatureFlag flag;
};
inline constexpr std::array mappings{
    FeatureMapping{0, VK_FEATURE(Features, robustBufferAccess), FeatureFlag::RobustBufferAccess},
    FeatureMapping{0, VK_FEATURE(Features, independentBlend), FeatureFlag::IndependentBlend},
    FeatureMapping{0, VK_FEATURE(Features, dualSrcBlend), FeatureFlag::DualSrcBlend},
    FeatureMapping{0, VK_FEATURE(Features, depthClamp), FeatureFlag::DepthClamp},
    FeatureMapping{0, VK_FEATURE(Features, depthBiasClamp), FeatureFlag::DepthBiasClamp},
    FeatureMapping{0, VK_FEATURE(Features, multiViewport), FeatureFlag::MultiViewport},
    FeatureMapping{0, VK_FEATURE(Features, geometryShader), FeatureFlag::GeometryShader},
    FeatureMapping{0, VK_FEATURE(Features, tessellationShader), FeatureFlag::TessellationShader},
    FeatureMapping{0, VK_FEATURE(Features, depthBounds), FeatureFlag::DepthBounds},
    FeatureMapping{0, VK_FEATURE(Features, multiDrawIndirect), FeatureFlag::MultiDrawIndirect},
    FeatureMapping{0, VK_FEATURE(Features, occlusionQueryPrecise), FeatureFlag::OcclusionQueryPrecise},
    FeatureMapping{0, VK_FEATURE(Features, pipelineStatisticsQuery), FeatureFlag::PipelineStatisticsQuery},
    FeatureMapping{layout::Vulkan12Features_type, VK_FEATURE(Vulkan12Features, drawIndirectCount),
                   FeatureFlag::DrawIndirectCount},
    FeatureMapping{layout::Vulkan12Features_type, VK_FEATURE(Vulkan12Features, separateDepthStencilLayouts),
                   FeatureFlag::SeparateDepthStencilLayouts},
    FeatureMapping{layout::SeparateDepthStencilLayoutsFeatures_type,
                   VK_FEATURE(SeparateDepthStencilLayoutsFeatures, separateDepthStencilLayouts),
                   FeatureFlag::SeparateDepthStencilLayouts},
    FeatureMapping{layout::Vulkan12Features_type, VK_FEATURE(Vulkan12Features, hostQueryReset),
                   FeatureFlag::HostQueryReset},
    FeatureMapping{layout::HostQueryResetFeatures_type, VK_FEATURE(HostQueryResetFeatures, hostQueryReset),
                   FeatureFlag::HostQueryReset},
    FeatureMapping{layout::Vulkan12Features_type, VK_FEATURE(Vulkan12Features, timelineSemaphore),
                   FeatureFlag::TimelineSemaphore},
    FeatureMapping{layout::TimelineSemaphoreFeatures_type, VK_FEATURE(TimelineSemaphoreFeatures, timelineSemaphore),
                   FeatureFlag::TimelineSemaphore},
    FeatureMapping{layout::Vulkan12Features_type, VK_FEATURE(Vulkan12Features, bufferDeviceAddress),
                   FeatureFlag::BufferDeviceAddress},
    FeatureMapping{layout::BufferDeviceAddressFeatures_type,
                   VK_FEATURE(BufferDeviceAddressFeatures, bufferDeviceAddress), FeatureFlag::BufferDeviceAddress},
    FeatureMapping{layout::Vulkan11Features_type, VK_FEATURE(Vulkan11Features, multiview), FeatureFlag::Multiview},
    FeatureMapping{layout::MultiviewFeatures_type, VK_FEATURE(MultiviewFeatures, multiview), FeatureFlag::Multiview},
    FeatureMapping{layout::Vulkan12Features_type, VK_FEATURE(Vulkan12Features, imagelessFramebuffer),
                   FeatureFlag::ImagelessFramebuffer},
    FeatureMapping{layout::ImagelessFramebufferFeatures_type,
                   VK_FEATURE(ImagelessFramebufferFeatures, imagelessFramebuffer), FeatureFlag::ImagelessFramebuffer},
};

#undef VK_FEATURE

} // namespace vitreo::winapi::vulkan_features
