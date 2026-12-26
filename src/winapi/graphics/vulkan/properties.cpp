// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <array>
#include <cstring>
#include <limits>
#include <string>

/// @file properties.cpp
/// @brief The property structures vkGetPhysicalDeviceProperties2 fills.
///
/// Contract: Vulkan spec "Devices" / "Limits": VkPhysicalDeviceIDProperties,
/// SubgroupProperties, Maintenance3Properties, MultiviewProperties,
/// ProtectedMemoryProperties, DriverProperties, FloatControlsProperties,
/// DescriptorIndexingProperties, DepthStencilResolveProperties,
/// SamplerFilterMinmaxProperties, TimelineSemaphoreProperties and the
/// Vulkan11Properties / Vulkan12Properties aggregates. Every value states
/// what this implementation does:
/// - the adapter LUID is the one DXGI and D3DKMT report for the same adapter,
///   so an application can match the Vulkan device to its DXGI adapter;
/// - subgroups are Apple SIMD-groups of 32 in compute and fragment shaders,
///   with the operations SPIRV-Cross lowers to MSL simd functions;
/// - multiview draws each view of a subpass's mask into its own layer (up to
///   32 views); protected memory, descriptor indexing and min/max filtering
///   are not offered (their counts are 0 or VK_FALSE);
/// - shaders compile with MTLMathModeSafe: signed zero, infinity and NaN are
///   preserved and rounding is round-to-nearest-even; denormal behaviour is
///   not guaranteed either way;
/// - depth/stencil resolves are SAMPLE_ZERO (renderpass.cpp);
/// - driverID is 0: this driver has no Khronos-registered ID, and its
///   conformance version is 0.0.0.0 (not submitted for conformance).

namespace vitreo::winapi::inline vulkan {
namespace {
namespace l = vulkan_instance_layout;

#define P(structure, member) l::PhysicalDevice##structure##_##member

constexpr u32 kSubgroupSize = 32;
constexpr u32 kSubgroupStages = 0x10 | 0x20;  // VK_SHADER_STAGE_FRAGMENT_BIT | COMPUTE_BIT
constexpr u32 kSubgroupOperations = l::subgroup_basic | l::subgroup_vote | l::subgroup_arithmetic |
                                    l::subgroup_ballot | l::subgroup_shuffle | l::subgroup_shuffle_relative |
                                    l::subgroup_quad;
constexpr u32 kMaxPerSetDescriptors = 1u << 20;  // descriptors.cpp kMaxSetSlots
constexpr u64 kMaxMemoryAllocationSize = 1ull << 32;
constexpr u32 kResources = 500000, kSamplers = 1024;
/// A 32-bit view mask, each view drawn into its own layer (draws.cpp).
constexpr u32 kMaxMultiviewViews = 32;
constexpr u32 kMaxMultiviewInstanceIndex = (1u << 27) - 1;

std::array<u8, 16> device_uuid() {
    static constexpr std::array<u8, 16> kUuid{'V', 'i', 't', 'r', 'e', 'o', '-', 'M',
                                              'e', 't', 'a', 'l', '-', 'g', 'p', 'u'};
    return kUuid;
}
std::array<u8, 16> driver_uuid() {
    static constexpr std::array<u8, 16> kUuid{'V', 'i', 't', 'r', 'e', 'o', '-', 'v',
                                              'k', '-', 'd', 'r', 'v', '-', '0', '1'};
    return kUuid;
}

struct Writer {
    Marshaler& m;
    GuestAddr base;
    bool wide;
    void u32_at(l::Offset at, u32 value) const { (void)m.write_u32(base + at(wide), value); }
    void u64_at(l::Offset at, u64 value) const { (void)m.write_u64(base + at(wide), value); }
    void bytes_at(l::Offset at, const void* data, usize size) const {
        (void)m.memory().write_bytes(base + at(wide), static_cast<const Byte*>(data), size);
    }
    void string_at(l::Offset at, const std::string& text, usize capacity) const {
        std::string padded = text.substr(0, capacity - 1);
        padded.resize(capacity, '\0');
        bytes_at(at, padded.data(), capacity);
    }
};

void write_luid(const Writer& w, l::Offset luid, l::Offset node_mask, l::Offset valid) {
    const u32 parts[2] = {display_device_identity::ADAPTER_LUID_LOW, display_device_identity::ADAPTER_LUID_HIGH};
    w.bytes_at(luid, parts, sizeof(parts));
    w.u32_at(node_mask, 1);
    w.u32_at(valid, 1);
}

} // namespace

// Members shared by the 1.2 aggregate and its promoted structures.
#define VITREO_DRIVER(S)                                                                     \
    w.u32_at(P(S, driverID), 0);                                                             \
    w.string_at(P(S, driverName), "Vitreo", 256);                                            \
    w.string_at(P(S, driverInfo), "Vitreo Vulkan on Metal", 256);                            \
    w.bytes_at(P(S, conformanceVersion), zero4.data(), 4)
#define VITREO_FLOAT_CONTROLS(S)                                                             \
    w.u32_at(P(S, denormBehaviorIndependence), l::float_controls_all);                       \
    w.u32_at(P(S, roundingModeIndependence), l::float_controls_all);                         \
    w.u32_at(P(S, shaderSignedZeroInfNanPreserveFloat16), 1);                                \
    w.u32_at(P(S, shaderSignedZeroInfNanPreserveFloat32), 1);                                \
    w.u32_at(P(S, shaderSignedZeroInfNanPreserveFloat64), 0);                                \
    w.u32_at(P(S, shaderDenormPreserveFloat16), 0);                                          \
    w.u32_at(P(S, shaderDenormPreserveFloat32), 0);                                          \
    w.u32_at(P(S, shaderDenormPreserveFloat64), 0);                                          \
    w.u32_at(P(S, shaderDenormFlushToZeroFloat16), 0);                                       \
    w.u32_at(P(S, shaderDenormFlushToZeroFloat32), 0);                                       \
    w.u32_at(P(S, shaderDenormFlushToZeroFloat64), 0);                                       \
    w.u32_at(P(S, shaderRoundingModeRTEFloat16), 1);                                         \
    w.u32_at(P(S, shaderRoundingModeRTEFloat32), 1);                                         \
    w.u32_at(P(S, shaderRoundingModeRTEFloat64), 0);                                         \
    w.u32_at(P(S, shaderRoundingModeRTZFloat16), 0);                                         \
    w.u32_at(P(S, shaderRoundingModeRTZFloat32), 0);                                         \
    w.u32_at(P(S, shaderRoundingModeRTZFloat64), 0)
#define VITREO_DESCRIPTOR_INDEXING(S)                                                        \
    w.u32_at(P(S, maxUpdateAfterBindDescriptorsInAllPools), kResources);                     \
    w.u32_at(P(S, shaderUniformBufferArrayNonUniformIndexingNative), 0);                     \
    w.u32_at(P(S, shaderSampledImageArrayNonUniformIndexingNative), 0);                      \
    w.u32_at(P(S, shaderStorageBufferArrayNonUniformIndexingNative), 0);                     \
    w.u32_at(P(S, shaderStorageImageArrayNonUniformIndexingNative), 0);                      \
    w.u32_at(P(S, shaderInputAttachmentArrayNonUniformIndexingNative), 0);                   \
    w.u32_at(P(S, robustBufferAccessUpdateAfterBind), 0);                                    \
    w.u32_at(P(S, quadDivergentImplicitLod), 0);                                             \
    w.u32_at(P(S, maxPerStageDescriptorUpdateAfterBindSamplers), kSamplers);                 \
    w.u32_at(P(S, maxPerStageDescriptorUpdateAfterBindUniformBuffers), kResources);          \
    w.u32_at(P(S, maxPerStageDescriptorUpdateAfterBindStorageBuffers), kResources);          \
    w.u32_at(P(S, maxPerStageDescriptorUpdateAfterBindSampledImages), kResources);           \
    w.u32_at(P(S, maxPerStageDescriptorUpdateAfterBindStorageImages), kResources);           \
    w.u32_at(P(S, maxPerStageDescriptorUpdateAfterBindInputAttachments), 8);                 \
    w.u32_at(P(S, maxPerStageUpdateAfterBindResources), kResources);                         \
    w.u32_at(P(S, maxDescriptorSetUpdateAfterBindSamplers), kSamplers);                      \
    w.u32_at(P(S, maxDescriptorSetUpdateAfterBindUniformBuffers), kResources);               \
    w.u32_at(P(S, maxDescriptorSetUpdateAfterBindUniformBuffersDynamic), 64);                \
    w.u32_at(P(S, maxDescriptorSetUpdateAfterBindStorageBuffers), kResources);               \
    w.u32_at(P(S, maxDescriptorSetUpdateAfterBindStorageBuffersDynamic), 64);                \
    w.u32_at(P(S, maxDescriptorSetUpdateAfterBindSampledImages), kResources);                \
    w.u32_at(P(S, maxDescriptorSetUpdateAfterBindStorageImages), kResources);                \
    w.u32_at(P(S, maxDescriptorSetUpdateAfterBindInputAttachments), 8)
#define VITREO_RESOLVE(S)                                                                    \
    w.u32_at(P(S, supportedDepthResolveModes), l::resolve_mode_sample_zero);                 \
    w.u32_at(P(S, supportedStencilResolveModes), l::resolve_mode_sample_zero);               \
    w.u32_at(P(S, independentResolveNone), 1);                                               \
    w.u32_at(P(S, independentResolve), 0)
#define VITREO_MINMAX(S)                                                                     \
    w.u32_at(P(S, filterMinmaxSingleComponentFormats), 0);                                   \
    w.u32_at(P(S, filterMinmaxImageComponentMapping), 0)

bool VulkanManager::write_property_struct(Marshaler& m, GuestAddr node, u32 type, u32 framebuffer_samples) const {
    const Writer w{m, node, m.cpu_is_64bit()};
    const std::array<u8, 4> zero4{};
    const auto device = device_uuid(), driver = driver_uuid();
    switch (type) {
    case l::IDProperties_type:
        w.bytes_at(P(IDProperties, deviceUUID), device.data(), 16);
        w.bytes_at(P(IDProperties, driverUUID), driver.data(), 16);
        write_luid(w, P(IDProperties, deviceLUID), P(IDProperties, deviceNodeMask), P(IDProperties, deviceLUIDValid));
        return true;
    case l::SubgroupProperties_type:
        w.u32_at(P(SubgroupProperties, subgroupSize), kSubgroupSize);
        w.u32_at(P(SubgroupProperties, supportedStages), kSubgroupStages);
        w.u32_at(P(SubgroupProperties, supportedOperations), kSubgroupOperations);
        w.u32_at(P(SubgroupProperties, quadOperationsInAllStages), 0);
        return true;
    case l::Maintenance3Properties_type:
        w.u32_at(P(Maintenance3Properties, maxPerSetDescriptors), kMaxPerSetDescriptors);
        w.u64_at(P(Maintenance3Properties, maxMemoryAllocationSize), kMaxMemoryAllocationSize);
        return true;
    case l::MultiviewProperties_type:
        w.u32_at(P(MultiviewProperties, maxMultiviewViewCount), kMaxMultiviewViews);
        w.u32_at(P(MultiviewProperties, maxMultiviewInstanceIndex), kMaxMultiviewInstanceIndex);
        return true;
    case l::ProtectedMemoryProperties_type:
        w.u32_at(P(ProtectedMemoryProperties, protectedNoFault), 0);
        return true;
    case l::DriverProperties_type:
        VITREO_DRIVER(DriverProperties);
        return true;
    case l::FloatControlsProperties_type:
        VITREO_FLOAT_CONTROLS(FloatControlsProperties);
        return true;
    case l::DescriptorIndexingProperties_type:
        VITREO_DESCRIPTOR_INDEXING(DescriptorIndexingProperties);
        return true;
    case l::DepthStencilResolveProperties_type:
        VITREO_RESOLVE(DepthStencilResolveProperties);
        return true;
    case l::SamplerFilterMinmaxProperties_type:
        VITREO_MINMAX(SamplerFilterMinmaxProperties);
        return true;
    case l::TimelineSemaphoreProperties_type:
        w.u64_at(P(TimelineSemaphoreProperties, maxTimelineSemaphoreValueDifference),
                 std::numeric_limits<u64>::max() >> 1);
        return true;
    case l::Vulkan11Properties_type:
        w.bytes_at(P(Vulkan11Properties, deviceUUID), device.data(), 16);
        w.bytes_at(P(Vulkan11Properties, driverUUID), driver.data(), 16);
        write_luid(w, P(Vulkan11Properties, deviceLUID), P(Vulkan11Properties, deviceNodeMask),
                   P(Vulkan11Properties, deviceLUIDValid));
        w.u32_at(P(Vulkan11Properties, subgroupSize), kSubgroupSize);
        w.u32_at(P(Vulkan11Properties, subgroupSupportedStages), kSubgroupStages);
        w.u32_at(P(Vulkan11Properties, subgroupSupportedOperations), kSubgroupOperations);
        w.u32_at(P(Vulkan11Properties, subgroupQuadOperationsInAllStages), 0);
        w.u32_at(P(Vulkan11Properties, pointClippingBehavior), l::point_clipping_all_planes);
        w.u32_at(P(Vulkan11Properties, maxMultiviewViewCount), kMaxMultiviewViews);
        w.u32_at(P(Vulkan11Properties, maxMultiviewInstanceIndex), kMaxMultiviewInstanceIndex);
        w.u32_at(P(Vulkan11Properties, protectedNoFault), 0);
        w.u32_at(P(Vulkan11Properties, maxPerSetDescriptors), kMaxPerSetDescriptors);
        w.u64_at(P(Vulkan11Properties, maxMemoryAllocationSize), kMaxMemoryAllocationSize);
        return true;
    case l::Vulkan12Properties_type:
        VITREO_DRIVER(Vulkan12Properties);
        VITREO_FLOAT_CONTROLS(Vulkan12Properties);
        VITREO_DESCRIPTOR_INDEXING(Vulkan12Properties);
        VITREO_RESOLVE(Vulkan12Properties);
        VITREO_MINMAX(Vulkan12Properties);
        w.u64_at(P(Vulkan12Properties, maxTimelineSemaphoreValueDifference), std::numeric_limits<u64>::max() >> 1);
        w.u32_at(P(Vulkan12Properties, framebufferIntegerColorSampleCounts), framebuffer_samples);
        return true;
    case l::PointClippingProperties_type:
        // Metal discards a point whose position lies outside the clip volume
        // or any user clip distance, never clipping it partially.
        w.u32_at(P(PointClippingProperties, pointClippingBehavior), l::point_clipping_all_planes);
        return true;
    default:
        return false;
    }
}

#undef VITREO_DRIVER
#undef VITREO_FLOAT_CONTROLS
#undef VITREO_DESCRIPTOR_INDEXING
#undef VITREO_RESOLVE
#undef VITREO_MINMAX
#undef P

} // namespace vitreo::winapi::vulkan
