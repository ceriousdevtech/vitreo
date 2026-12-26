// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "graphics/contracts/backend_render_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/chain.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "graphics/contracts/backend_device.hpp"

#include <cmath>
#include <cstring>
#include <optional>
#include <cstdio>
#include <mutex>

/// @file samplers.cpp
/// @brief vkCreateSampler / vkDestroySampler.
///
/// Contract: Vulkan spec "Samplers" (VkSamplerCreateInfo valid usage). Every
/// state maps onto Metal's sampler: the six border colours are exactly
/// Metal's three (transparent black, opaque black, opaque white) in float or
/// integer form; MIRROR_CLAMP_TO_EDGE is MTLSamplerAddressModeMirrorClampToEdge;
/// unnormalizedCoordinates is normalizedCoordinates = NO; mipLodBias is
/// MTLSamplerDescriptor.lodBias (macOS 26; earlier systems log that the bias
/// is not applied).

namespace vitreo::winapi::inline vulkan {
namespace {

namespace l = vulkan_instance_layout;
using vulkan_args::read_handle64;

/// Apple GPUs: up to 16x anisotropy (MTLSamplerDescriptor.maxAnisotropy).
constexpr float kMaxAnisotropy = 16.0f;
/// VkPhysicalDeviceLimits::maxSamplerLodBias reported by this device.
constexpr float kMaxSamplerLodBias = 16.0f;

std::optional<::vitreo::graphics::BackendAddressMode> address_mode(u32 mode) {
    using ::vitreo::graphics::BackendAddressMode;
    if (mode == l::address_repeat) return BackendAddressMode::Wrap;
    if (mode == l::address_mirrored_repeat) return BackendAddressMode::Mirror;
    if (mode == l::address_clamp_to_edge) return BackendAddressMode::Clamp;
    if (mode == l::address_clamp_to_border) return BackendAddressMode::Border;
    if (mode == l::address_mirror_clamp_to_edge) return BackendAddressMode::MirrorOnce;
    return std::nullopt;
}

/// VkBorderColor as the D3DCOLOR (0xAARRGGBB) the backend quantizes; the
/// three values are exactly Metal's three border colours.
std::optional<u32> border_color(u32 color) {
    if (color == l::border_float_transparent_black || color == l::border_int_transparent_black) return 0x00000000u;
    if (color == l::border_float_opaque_black || color == l::border_int_opaque_black) return 0xFF000000u;
    if (color == l::border_float_opaque_white || color == l::border_int_opaque_white) return 0xFFFFFFFFu;
    return std::nullopt;
}

} // namespace

void VulkanManager::impl_vkCreateSampler(Marshaler& m) {
    // VkResult vkCreateSampler(VkDevice, const VkSamplerCreateInfo*,
    //                          const VkAllocationCallbacks*, VkSampler*)
    const auto device = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    if (!info || !output) return;
    (void)m.write_u64(output, 0);
    const auto word = [&](l::Offset at) { return m.memory().read_u32(info + at(wide)); };
    const auto real = [&](l::Offset at) -> std::optional<float> {
        const auto bits = m.memory().read_u32(info + at(wide));
        if (!bits) return std::nullopt;
        float value;
        const u32 raw = bits.value();
        std::memcpy(&value, &raw, sizeof(value));
        return value;
    };
    const auto type = word(l::SamplerCreateInfo_sType);
    const auto next = m.read_ptr(info + l::SamplerCreateInfo_pNext(wide));
    const auto flags = word(l::SamplerCreateInfo_flags);
    const auto mag = word(l::SamplerCreateInfo_magFilter);
    const auto min = word(l::SamplerCreateInfo_minFilter);
    const auto mip = word(l::SamplerCreateInfo_mipmapMode);
    const auto u = word(l::SamplerCreateInfo_addressModeU);
    const auto v = word(l::SamplerCreateInfo_addressModeV);
    const auto w = word(l::SamplerCreateInfo_addressModeW);
    const auto bias = real(l::SamplerCreateInfo_mipLodBias);
    const auto anisotropy_enable = word(l::SamplerCreateInfo_anisotropyEnable);
    const auto anisotropy = real(l::SamplerCreateInfo_maxAnisotropy);
    const auto compare_enable = word(l::SamplerCreateInfo_compareEnable);
    const auto compare = word(l::SamplerCreateInfo_compareOp);
    const auto min_lod = real(l::SamplerCreateInfo_minLod);
    const auto max_lod = real(l::SamplerCreateInfo_maxLod);
    const auto border = word(l::SamplerCreateInfo_borderColor);
    const auto unnormalized = word(l::SamplerCreateInfo_unnormalizedCoordinates);
    if (!type || !next || !flags || !mag || !min || !mip || !u || !v || !w || !bias || !anisotropy_enable ||
        !anisotropy || !compare_enable || !compare || !min_lod || !max_lod || !border || !unnormalized ||
        type.value() != l::SamplerCreateInfo_type || flags.value()) {
        return;
    }
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    // VUID-VkSamplerCreateInfo-pNext-pNext: VkSamplerReductionModeCreateInfo
    // is processed; VkSamplerYcbcrConversionInfo is invalid while
    // samplerYcbcrConversion is FALSE; structures of extensions not exposed
    // (custom border colours, border swizzle, cubic weights, descriptor
    // buffer capture data) are skipped.
    const bool walked = vulkan_chain::walk(m, next.value(), [&](u32 kind, GuestAddr node) {
        if (kind == l::SamplerReductionModeCreateInfo_type) {
            // samplerFilterMinmax is not reported: only the weighted average
            // (the default reduction) is valid here.
            const auto mode = m.memory().read_u32(node + l::SamplerReductionModeCreateInfo_reductionMode(wide));
            return mode && mode.value() == l::reduction_weighted_average;
        }
        return kind != l::SamplerYcbcrConversionInfo_type;
    });
    if (!walked) return;
    const auto filter_of = [](u32 f) -> std::optional<::vitreo::graphics::BackendFilter> {
        if (f == l::filter_nearest) return ::vitreo::graphics::BackendFilter::Nearest;
        if (f == l::filter_linear) return ::vitreo::graphics::BackendFilter::Linear;
        return std::nullopt;
    };
    const auto mag_filter = filter_of(mag.value()), min_filter = filter_of(min.value());
    const auto mode_u = address_mode(u.value()), mode_v = address_mode(v.value()), mode_w = address_mode(w.value());
    const auto color = border_color(border.value());
    const bool uses_border = u.value() == l::address_clamp_to_border || v.value() == l::address_clamp_to_border ||
                             w.value() == l::address_clamp_to_border;
    if (!mag_filter || !min_filter || (mip.value() != l::mipmap_nearest && mip.value() != l::mipmap_linear) ||
        !mode_u || !mode_v || !mode_w || (uses_border && !color) ||
        std::isnan(min_lod.value()) || std::isnan(max_lod.value()) || max_lod.value() < min_lod.value() ||
        std::fabs(bias.value()) > kMaxSamplerLodBias ||
        (anisotropy_enable.value() && (anisotropy.value() < 1.0f || anisotropy.value() > kMaxAnisotropy)) ||
        (compare_enable.value() && compare.value() > l::compare_always)) {
        return;
    }
    // VUID-VkSamplerCreateInfo-unnormalizedCoordinates-01072..01076.
    if (unnormalized.value() &&
        (min.value() != mag.value() || mip.value() != l::mipmap_nearest || min_lod.value() != 0.0f ||
         max_lod.value() != 0.0f || anisotropy_enable.value() || compare_enable.value() ||
         (u.value() != l::address_clamp_to_edge && u.value() != l::address_clamp_to_border) ||
         (v.value() != l::address_clamp_to_edge && v.value() != l::address_clamp_to_border))) {
        return;
    }
    std::lock_guard lock(m_queue_mutex);
    if (!m_devices.contains(device)) return;
    SamplerState state;
    state.device = device;
    auto& desc = state.desc;
    desc.min_filter = *min_filter;
    desc.mag_filter = *mag_filter;
    desc.mip_filter = mip.value() == l::mipmap_linear ? ::vitreo::graphics::BackendFilter::Linear : ::vitreo::graphics::BackendFilter::Nearest;
    desc.mipmaps_enabled = !unnormalized.value();
    desc.address_u = *mode_u;
    desc.address_v = *mode_v;
    desc.address_w = *mode_w;
    desc.max_anisotropy = anisotropy_enable.value() ? static_cast<unsigned>(std::lround(anisotropy.value())) : 1u;
    desc.comparison_enabled = compare_enable.value() != 0;
    // VkCompareOp and BackendCompare list the same eight tests in one order.
    desc.comparison = static_cast<::vitreo::graphics::BackendCompare>(compare_enable.value() ? compare.value() : 0u);
    desc.lod_min_clamp = min_lod.value();
    desc.lod_max_clamp = max_lod.value();
    desc.border_color = color.value_or(0);
    desc.normalized_coordinates = unnormalized.value() == 0;
    state.lod_bias = bias.value();
    // mipLodBias: applied by the sampler (BackendSamplerDesc::sampler_lod_bias).
    desc.lod_bias = bias.value();
    desc.sampler_lod_bias = true;
    state.record = {m_shader_resources, state.device};
    const u64 handle = state.record.handle();
    if (handle == 0) {
        m.set_return(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    if (m.write_u64(output, handle).is_err()) return;
    if (m_backend) state.word = m_backend->sampler_word(state.desc);
    if (state.word != 0) {
        state.record->word = state.word;
        state.record->types = 1u << l::descriptor_sampler;
    }
    m_samplers.emplace(handle, std::move(state));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroySampler(Marshaler& m) {
    usize index = 1;
    const u64 sampler = read_handle64(m, index);
    std::lock_guard lock(m_queue_mutex);
    const auto it = m_samplers.find(sampler);
    if (it != m_samplers.end() && it->second.device == m.arg_ptr(0)) m_samplers.erase(it);
}

void VulkanManager::impl_vkCreateSamplerYcbcrConversion(Marshaler& m) {
    // VUID-vkCreateSamplerYcbcrConversion-None-01648: samplerYcbcrConversion
    // is not offered.
    const GuestAddr output = m.arg_ptr(3);
    if (output) (void)m.write_u64(output, 0);
    m.set_return(l::validation_failed);
}

void VulkanManager::impl_vkDestroySamplerYcbcrConversion(Marshaler& m) {
    // No conversion is ever created; VK_NULL_HANDLE is a no-op.
    (void)m;
}

} // namespace vitreo::winapi::vulkan
