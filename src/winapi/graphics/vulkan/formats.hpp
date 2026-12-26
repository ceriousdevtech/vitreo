// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "graphics/contracts/format_converter.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <vitreo/common.hpp>

#include <array>

/// @file formats.hpp
/// @brief Every core VkFormat: backend storage, texel blocks and features.
///
/// The rows are generated (tools/generate_vulkan_formats.py, format_table.inc)
/// from vulkan_core.h so every core format 1..184 has one. A format Metal has
/// no layout for is stored as an emulated backend format and transcoded on
/// every copy (graphics/contracts/format_emulated_list.hpp).
///
/// Feature rows follow the Apple GPU (family 7+) rows of Apple's "Metal
/// feature set tables": normalized and float colour formats filter, render,
/// blend and write; integer formats render and write but neither filter nor
/// blend; sRGB formats are not shader-writable; compressed formats are
/// sampled; depth formats filter and attach. Emulated formats are rendered,
/// sampled and copied through their storage; only those whose storage holds
/// the guest's logical channels unchanged (the B8G8R8A8 integer/snorm swaps)
/// are shader-writable, since a SPIR-V storage-image format names layouts
/// Metal cannot store otherwise.

namespace vitreo::winapi::vulkan_formats {

namespace l = vulkan_instance_layout;
using ::vitreo::graphics::PixelFormat;

enum class Numeric : u8 {
    Unorm, Snorm, Uscaled, Sscaled, Uint, Sint, Float, Srgb, Depth, Stencil, DepthStencil
};

struct Format {
    u32 vk{0};
    PixelFormat pixel{PixelFormat::Unknown};
    u8 block_bytes{0};   ///< Bytes per texel block (the guest's texel size).
    u8 block_width{1};   ///< Texel block extent (4x4 BC/ETC2, WxH ASTC).
    u8 block_height{1};
    Numeric numeric{Numeric::Unorm};
    u32 optimal{0};      ///< optimalTilingFeatures.
    u32 linear{0};       ///< linearTilingFeatures.
    u32 buffer{0};       ///< bufferFeatures.
    /// The VkFormat's alpha is fixed at one (BC1 RGB): views read A as 1.
    bool alpha_one{false};
};

inline constexpr u32 transfer = l::ff_transfer_src | l::ff_transfer_dst;
inline constexpr u32 blit = l::ff_blit_src | l::ff_blit_dst;
inline constexpr u32 color_all = l::ff_sampled | l::ff_linear | l::ff_storage | l::ff_color | l::ff_blend |
                                 blit | transfer;
inline constexpr u32 color_srgb = l::ff_sampled | l::ff_linear | l::ff_color | l::ff_blend | blit | transfer;
/// Integer colour formats blit (nearest only, signedness kept: spec
/// "Required Format Support" marks BLIT_SRC/BLIT_DST on every 8/16/32-bit
/// UINT/SINT format); blit.cpp draws them through its integer pipelines.
inline constexpr u32 color_int = l::ff_sampled | l::ff_storage | l::ff_color | blit | transfer;
/// Native packed 16-bit / shared-exponent / BGR10A2: no SPIR-V storage format.
inline constexpr u32 color_packed = color_srgb;
inline constexpr u32 color_emulated = color_srgb;
/// Emulated integer formats sample and render through storage that holds
/// the logical channels, so the integer blit pipelines serve them as well.
inline constexpr u32 color_emulated_int = l::ff_sampled | l::ff_color | blit | transfer;
inline constexpr u32 color_emulated_storage = color_all;
inline constexpr u32 color_emulated_int_storage = color_int;
inline constexpr u32 compressed = l::ff_sampled | l::ff_linear | l::ff_blit_src | transfer;
inline constexpr u32 depth = l::ff_sampled | l::ff_linear | l::ff_depth | l::ff_blit_src | transfer;
/// Depth formats without stencil are also blit destinations (blit.cpp's
/// depth-writing pipeline); scaled stencil blits do not exist, so formats
/// with a stencil aspect stay BLIT_SRC only.
inline constexpr u32 depth_only = depth | l::ff_blit_dst;
inline constexpr u32 stencil = l::ff_sampled | l::ff_depth | transfer;
// Linear colour on desktop GPUs commonly includes STORAGE and COLOR (gpuinfo:
// R8_UNORM linear STORAGE ~77%, COLOR/BLEND ~82%). Metal buffer-backed
// textures accept ShaderWrite and RenderTarget, so both are real here.
inline constexpr u32 linear_color =
    l::ff_sampled | l::ff_linear | l::ff_storage | l::ff_color | l::ff_blend | blit | transfer;
inline constexpr u32 linear_int = l::ff_sampled | l::ff_storage | l::ff_color | blit | transfer;
inline constexpr u32 texel_rw = l::ff_vertex | l::ff_uniform_texel | l::ff_storage_texel;
inline constexpr u32 texel_ro = l::ff_vertex | l::ff_uniform_texel;
/// R32_UINT / R32_SINT: image and texel-buffer atomics, native in MSL 3.1
/// (pipelines.cpp raise_msl_version_for_image_atomics) on textures carrying
/// MTLTextureUsageShaderAtomic (metal_atomic_usage). The spec's "Required
/// Format Support" marks both bits mandatory for these two formats.
inline constexpr u32 color_int_atomic = color_int | l::ff_storage_atomic;
inline constexpr u32 texel_rw_atomic = texel_rw | l::ff_storage_texel_atomic;

inline constexpr auto TABLE = [] {
    auto formats = std::to_array<Format>({
#include "winapi/graphics/vulkan/format_table.inc"
    });
    // Both Metal texture paths share the same storage-image format support.
    for (auto& format : formats) {
        if (!(format.optimal & l::ff_storage)) format.linear &= ~l::ff_storage;
    }
    return formats;
}();

[[nodiscard]] constexpr const Format* find(u32 vk) {
    // Core formats are dense 1..184 in generated order.
    if (vk >= 1 && vk <= std::size(TABLE) && TABLE[vk - 1].vk == vk) return &TABLE[vk - 1];
    return nullptr;
}

[[nodiscard]] constexpr bool has_depth(const Format& f) {
    return f.numeric == Numeric::Depth || f.numeric == Numeric::DepthStencil;
}
[[nodiscard]] constexpr bool has_stencil(const Format& f) {
    return f.numeric == Numeric::Stencil || f.numeric == Numeric::DepthStencil;
}
[[nodiscard]] constexpr bool is_depth_stencil(const Format& f) { return has_depth(f) || has_stencil(f); }
[[nodiscard]] constexpr bool is_integer(const Format& f) {
    return f.numeric == Numeric::Uint || f.numeric == Numeric::Sint;
}
[[nodiscard]] constexpr bool is_compressed(const Format& f) { return f.block_width > 1 || f.block_height > 1; }
/// The aspects a whole-image subresource range of `f` names.
[[nodiscard]] constexpr u32 aspects(const Format& f) {
    return (has_depth(f) ? l::aspect_depth : 0u) | (has_stencil(f) ? l::aspect_stencil : 0u) |
           (is_depth_stencil(f) ? 0u : l::aspect_color);
}
/// The image usage that governs `aspect_mask` (refpage
/// VkImageStencilUsageCreateInfo; e.g. VUID-vkCmdCopyImage-aspect-06662..06665,
/// VkImageViewUsageCreateInfo): `usage` for the non-stencil aspects,
/// `stencil_usage` for the stencil aspect, both when the mask names both.
[[nodiscard]] constexpr u32 aspect_usage(u32 usage, u32 stencil_usage, u32 aspect_mask) {
    u32 result = ~0u;
    if (aspect_mask & ~l::aspect_stencil) result &= usage;
    if (aspect_mask & l::aspect_stencil) result &= stencil_usage;
    return aspect_mask ? result : 0u;
}
/// Vulkan "Compatible formats": the same texel block size and extent, both
/// colour (a depth/stencil format is compatible only with itself).
[[nodiscard]] constexpr bool view_compatible(const Format& a, const Format& b) {
    if (a.vk == b.vk) return true;
    return !is_depth_stencil(a) && !is_depth_stencil(b) && a.block_bytes == b.block_bytes &&
           a.block_width == b.block_width && a.block_height == b.block_height;
}

static_assert(std::size(TABLE) == 184, "every core VkFormat 1..184");

} // namespace vitreo::winapi::vulkan_formats
