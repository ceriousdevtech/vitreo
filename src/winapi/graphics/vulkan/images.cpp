// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"
#include "winapi/graphics/vulkan/refusal_log.hpp"

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/format_emulated.hpp"
#include "graphics/contracts/backend_texture_2d.hpp"
#include "graphics/contracts/backend_texture_3d.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/chain.hpp"
#include "winapi/graphics/vulkan/formats.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/vulkan_switches.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <mutex>

/// @file images.cpp
/// @brief Images, image views, format queries and the memory types behind them.
///
/// Contract: Vulkan spec "Images" (VkImageCreateInfo valid usage, image
/// creation limits from vkGetPhysicalDeviceImageFormatProperties), "Image
/// Views" (VkImageViewCreateInfo valid usage, view type compatibility table)
/// and "Memory Types". Every number comes from the generated SDK layout.
///
/// Storage: optimal images are textures placed in their VkDeviceMemory's
/// GPU-private heap at the bound offset (memory type 0), so images bound over
/// the same bytes alias as Vulkan requires; linear images alias the
/// CPU-visible heap the guest maps (memory type 1). 1D images are one-row 2D
/// textures, cube-compatible images 2D arrays viewed as cubes, 3D images
/// volume textures. Formats Metal cannot hold are emulated backend formats
/// transcoded on every copy (formats.hpp).

namespace vitreo::winapi::inline vulkan {
namespace {

namespace l = vulkan_instance_layout;
namespace vf = vulkan_formats;
using vulkan_args::read_handle64;

/// Apple-GPU texture limits (Metal feature set tables, Apple family 7+):
/// 1D/2D/cube 16384 via max_texture_size(), 3D 2048, 2048 array layers.
constexpr u32 kMaxImageDimension3D = 2048;
constexpr u32 kMaxImageArrayLayers = 2048;
/// VkImageCreateFlags this device implements (no sparse, protected or
/// disjoint memory: those features are reported unsupported).
constexpr u32 kSupportedImageFlags = l::image_mutable_format | l::image_cube_compatible |
                                     l::image_2d_array_compatible | l::image_block_texel_view |
                                     l::image_extended_usage | l::image_alias;

/// Format features one image usage bit needs (Vulkan spec, "Image Creation
/// Limits" / VUID-VkImageCreateInfo-usage-*).
bool usage_allowed(u32 features, u32 usage) {
    const std::pair<u32, u32> pairs[] = {
        {l::image_transfer_src, l::ff_transfer_src}, {l::image_transfer_dst, l::ff_transfer_dst},
        {l::image_sampled, l::ff_sampled},           {l::image_storage, l::ff_storage},
        {l::image_color_attachment, l::ff_color},    {l::image_depth_attachment, l::ff_depth},
    };
    for (const auto& [bit, feature] : pairs) {
        if ((usage & bit) && !(features & feature)) return false;
    }
    if ((usage & l::image_input_attachment) && !(features & (l::ff_color | l::ff_depth))) return false;
    return true;
}

constexpr u32 kKnownUsage = l::image_transfer_src | l::image_transfer_dst | l::image_sampled | l::image_storage |
                            l::image_color_attachment | l::image_depth_attachment | l::image_transient |
                            l::image_input_attachment;

/// Shader4ComponentMapping (3 bits per output: 0-3 R..A, 4 zero, 5 one;
/// bit 12 set) of a VkComponentMapping; 0 for the identity.
u16 component_mapping(const std::array<u32, 4>& components, bool alpha_one) {
    std::array<u32, 4> source{};
    bool identity = true;
    for (u32 i = 0; i < 4; ++i) {
        const u32 s = components[i];
        u32 src = i;
        if (s == l::swizzle_zero) src = 4;
        else if (s == l::swizzle_one) src = 5;
        else if (s >= l::swizzle_red && s <= l::swizzle_alpha) src = s - l::swizzle_red;
        if (alpha_one && src == 3) src = 5;
        source[i] = src;
        identity = identity && src == i;
    }
    if (identity) return 0;
    u16 mapping = 1u << 12;
    for (u32 i = 0; i < 4; ++i) mapping = static_cast<u16>(mapping | (source[i] << (3 * i)));
    return mapping;
}

u32 sample_count_mask(const ::vitreo::graphics::GraphicsBackendDevice& backend) {
    u32 mask = l::sample_1;
    if (backend.supports_texture_sample_count(2)) mask |= l::sample_2;
    if (backend.supports_texture_sample_count(4)) mask |= l::sample_4;
    if (backend.supports_texture_sample_count(8)) mask |= l::sample_8;
    return mask;
}

/// The backend texture an optimal image is: one description for the
/// placement size query (vkCreateImage, the format query) and the placed
/// texture itself (vkBindImageMemory), so VkMemoryRequirements describe
/// exactly the texture that is placed (MTLTextureUsagePixelFormatView changes
/// heapTextureSizeAndAlign).
struct TextureShape {
    u32 type{l::image_type_2d};
    u32 width{1}, height{1}, depth{1}, levels{1}, layers{1}, samples{1};
    u32 usage{0};  ///< usage | stencilUsage: every aspect's use.
    ::vitreo::graphics::PixelFormat pixel{::vitreo::graphics::PixelFormat::Unknown};
    bool depth_stencil{false};
    bool view_formats{false};  ///< needs_format_views().
};

::vitreo::graphics::BackendTexture2DDesc texture_2d_desc(const TextureShape& s) {
    ::vitreo::graphics::BackendTexture2DDesc desc{};
    desc.width = s.width;
    desc.height = s.height;
    desc.mip_levels = s.levels;
    desc.array_size = s.layers;
    desc.pixel_format = s.pixel;
    desc.sample_count = s.samples;
    desc.shader_resource = true;
    desc.depth_stencil = s.depth_stencil;
    desc.render_target = !s.depth_stencil &&
        (s.usage & (l::image_color_attachment | l::image_transfer_dst | l::image_input_attachment)) != 0;
    desc.unordered_access = (s.usage & l::image_storage) != 0;
    desc.pixel_format_view = s.view_formats;
    return desc;
}

::vitreo::graphics::BackendTexture3DDesc texture_3d_desc(const TextureShape& s) {
    ::vitreo::graphics::BackendTexture3DDesc desc{};
    desc.width = s.width;
    desc.height = s.height;
    desc.depth = s.depth;
    desc.mip_levels = s.levels;
    desc.pixel_format = s.pixel;
    desc.shader_resource = true;
    desc.render_target = (s.usage & (l::image_color_attachment | l::image_transfer_dst)) != 0;
    desc.unordered_access = (s.usage & l::image_storage) != 0;
    desc.pixel_format_view = s.view_formats;
    return desc;
}

/// Whether the backend texture must allow views in another format: the guest
/// may reinterpret it (MUTABLE_FORMAT, EXTENDED_USAGE), or shaders may read the
/// stencil aspect of a combined depth/stencil format, which Metal views as
/// X32_Stencil8. For such a texture the flag costs no compression.
bool needs_format_views(u32 flags, const vf::Format* format, u32 stencil_usage) {
    if (flags & (l::image_mutable_format | l::image_extended_usage)) return true;
    return format && vf::has_depth(*format) && vf::has_stencil(*format) &&
           (stencil_usage & (l::image_sampled | l::image_input_attachment)) != 0;
}

template <class Image>
TextureShape shape_of(const Image& image) {
    TextureShape s;
    s.type = image.image_type;
    s.width = image.width;
    s.height = image.height;
    s.depth = image.depth;
    s.levels = image.mip_levels;
    s.layers = image.array_layers;
    s.samples = image.samples;
    s.usage = image.usage | image.stencil_usage;
    s.pixel = image.pixel_format;
    s.depth_stencil = image.format && vf::is_depth_stencil(*image.format);
    s.view_formats = image.mutable_format || needs_format_views(image.flags, image.format, image.stencil_usage);
    return s;
}

/// BC formats are the compressed formats Metal holds in volume textures
/// (Metal feature set tables: ETC2/EAC and ASTC textures are 2D only).
bool compressed_volume_allowed(::vitreo::graphics::PixelFormat p) {
    using P = ::vitreo::graphics::PixelFormat;
    switch (p) {
    case P::BC1_RGBA: case P::BC1_RGBA_sRGB: case P::BC2_RGBA: case P::BC2_RGBA_sRGB:
    case P::BC3_RGBA: case P::BC3_RGBA_sRGB: case P::BC4_RUnorm: case P::BC4_RSnorm:
    case P::BC5_RGUnorm: case P::BC5_RGSnorm: case P::BC6H_RGBFloat: case P::BC6H_RGBUfloat:
    case P::BC7_RGBAUnorm: case P::BC7_RGBAUnorm_sRGB:
        return true;
    default:
        return false;
    }
}

/// Whether two formats' backend storage holds the same bytes, so a view of
/// one can reinterpret the other: both native (Metal reinterprets texels of
/// one size), or one emulated storage shared by both.
bool storage_reinterpretable(const vf::Format& a, const vf::Format& b) {
    if (a.pixel == b.pixel) return true;
    return !::vitreo::graphics::is_emulated_storage(a.pixel) && !::vitreo::graphics::is_emulated_storage(b.pixel);
}

/// The placement query for `shape` on `backend` in a heap of `storage`.
bool place(::vitreo::graphics::GraphicsBackendDevice& backend, const TextureShape& shape, u64& size, u64& alignment,
           ::vitreo::graphics::BackendHeapStorage storage = ::vitreo::graphics::BackendHeapStorage::Private) {
    if (!backend.supports_placement_heaps()) return false;
    return shape.type == l::image_type_3d
               ? backend.heap_texture_placement(texture_3d_desc(shape), size, alignment, storage)
               : backend.heap_texture_placement(texture_2d_desc(shape), size, alignment, storage);
}

} // namespace

// =============================================================================
// Format queries
// =============================================================================

void VulkanManager::write_format_properties(Marshaler& m, u32 format, GuestAddr output) const {
    const bool wide = m.cpu_is_64bit();
    const auto* f = vf::find(format);
    const bool usable = f && m_backend && m_backend->available();
    (void)m.write_u32(output + l::FormatProperties_linearTilingFeatures(wide), usable ? f->linear : 0);
    (void)m.write_u32(output + l::FormatProperties_optimalTilingFeatures(wide), usable ? f->optimal : 0);
    (void)m.write_u32(output + l::FormatProperties_bufferFeatures(wide), usable ? f->buffer : 0);
}

u32 VulkanManager::write_image_format_properties(Marshaler& m, GuestAddr output, u32 format, u32 type, u32 tiling,
                                                 u32 usage, u32 flags) const {
    const bool wide = m.cpu_is_64bit();
    std::vector<u8> zero(l::ImageFormatProperties_size(wide));
    if (m.memory().write_bytes(output, zero.data(), zero.size()).is_err()) return l::validation_failed;
    const auto* f = vf::find(format);
    if (!f || !m_backend || !m_backend->available() || f->pixel == ::vitreo::graphics::PixelFormat::Unknown) {
        return static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED);
    }
    const bool linear = tiling == l::tiling_linear;
    if ((!linear && tiling != l::tiling_optimal) ||
        (type != l::image_type_1d && type != l::image_type_2d && type != l::image_type_3d)) {
        return static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED);
    }
    const u32 features = linear ? f->linear : f->optimal;
    const bool depth_stencil = vf::is_depth_stencil(*f);
    // EXTENDED_USAGE: a usage only some compatible view format supports is
    // allowed on the image; the view validates it.
    if (!features || (flags & ~kSupportedImageFlags) || !usage || (usage & ~kKnownUsage) ||
        (!(flags & l::image_extended_usage) && !usage_allowed(features, usage)) ||
        (linear && (depth_stencil || (flags & l::image_cube_compatible))) ||
        ((flags & l::image_cube_compatible) && type != l::image_type_2d) ||
        ((flags & l::image_2d_array_compatible) && type != l::image_type_3d) ||
        ((flags & l::image_block_texel_view) && (!vf::is_compressed(*f) || !(flags & l::image_mutable_format))) ||
        (depth_stencil && type == l::image_type_3d) ||
        (vf::is_compressed(*f) && type == l::image_type_1d) ||
        (vf::is_compressed(*f) && type == l::image_type_3d && !compressed_volume_allowed(f->pixel)) ||
        // An emulated format's storage is not the guest's bytes, so no view
        // may reinterpret it (vkCreateImage refuses the same images).
        ((flags & l::image_mutable_format) && ::vitreo::graphics::is_emulated_storage(f->pixel))) {
        return static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED);
    }
    if (!linear) {
        // The answer vkCreateImage gives: the backend must place this shape
        // (format, type, usage, view reinterpretation) in a heap.
        TextureShape shape;
        shape.type = type;
        shape.width = f->block_width;
        shape.height = type == l::image_type_1d ? 1u : f->block_height;
        shape.layers = (flags & l::image_cube_compatible) ? 6u : 1u;
        shape.usage = usage;
        shape.pixel = f->pixel;
        shape.depth_stencil = depth_stencil;
        shape.view_formats = needs_format_views(flags, f, usage);
        u64 size = 0, alignment = 0;
        if (!place(*m_backend, shape, size, alignment)) return static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED);
    }
    const u32 max2d = m_backend->max_texture_size();
    u32 w = max2d, h = max2d, d = 1, layers = kMaxImageArrayLayers;
    if (type == l::image_type_1d) h = 1;
    if (type == l::image_type_3d) {
        w = h = d = kMaxImageDimension3D;
        layers = 1;
    }
    const auto extent = output + l::ImageFormatProperties_maxExtent(wide);
    (void)m.write_u32(extent + l::Extent3D_width(wide), w);
    (void)m.write_u32(extent + l::Extent3D_height(wide), h);
    (void)m.write_u32(extent + l::Extent3D_depth(wide), d);
    (void)m.write_u32(output + l::ImageFormatProperties_maxMipLevels(wide),
                      static_cast<u32>(std::bit_width(std::max({w, h, d}))));
    (void)m.write_u32(output + l::ImageFormatProperties_maxArrayLayers(wide), layers);
    // Vulkan spec: one sample for linear, non-2D, cube-compatible images and
    // formats that are neither colour- nor depth-renderable.
    const bool multisample = !linear && type == l::image_type_2d && !(flags & l::image_cube_compatible) &&
                             (features & (l::ff_color | l::ff_depth)) && !vf::is_compressed(*f) &&
                             !::vitreo::graphics::is_emulated_storage(f->pixel);
    (void)m.write_u32(output + l::ImageFormatProperties_sampleCounts(wide),
                      multisample ? sample_count_mask(*m_backend) : l::sample_1);
    (void)m.write_u64(output + l::ImageFormatProperties_maxResourceSize(wide), m_backend->max_buffer_length());
    return VK_SUCCESS;
}

// =============================================================================
// Memory types
// =============================================================================

void VulkanManager::write_physical_device_memory_properties(Marshaler& m, GuestAddr props) const {
    const bool wide = m.cpu_is_64bit();
    const auto types = props + l::PhysicalDeviceMemoryProperties_memoryTypes(wide);
    const auto heaps = props + l::PhysicalDeviceMemoryProperties_memoryHeaps(wide);
    const std::array<u8, l::PhysicalDeviceMemoryProperties_size.x64> zeroed{};
    (void)m.memory().write_bytes(props, zeroed.data(), l::PhysicalDeviceMemoryProperties_size(wide));
    if (!m_backend) return;
    const auto budget = m_backend->recommended_working_set_size();
    if (!budget) return;
    // Two heaps, as a card with video memory of its own reports them. The
    // memory is one, but its two uses are not equal: only private storage is
    // "most efficient for device access" (VkMemoryPropertyFlagBits), since
    // Metal keeps lossless compression there alone. With a single heap the
    // specification would make the host type DEVICE_LOCAL as well, and an
    // application that prefers memory with both properties then placed every
    // render target in CPU-visible storage.
    constexpr u32 type_stride = 8;   // VkMemoryType { flags, heapIndex }.
    constexpr u32 heap_stride = 16;  // VkMemoryHeap { u64 size, flags }.
    const bool placement = m_backend->supports_placement_heaps();
    // Without private placement heaps every allocation is host storage, and
    // the one heap is device-local as the specification requires.
    const u32 private_flags = placement ? l::memory_device_local : 0u;
    const u32 host_flags = l::memory_host_visible | l::memory_host_coherent | l::memory_host_cached |
                           (placement ? 0u : l::memory_device_local);
    (void)m.write_u32(props + l::PhysicalDeviceMemoryProperties_memoryTypeCount(wide), 2);
    (void)m.write_u32(types + kPrivateMemoryType * type_stride, private_flags);
    // Metal shared storage on Apple silicon is CPU-cached and coherent with
    // the GPU (unified memory), so the host type is HOST_CACHED as well.
    (void)m.write_u32(types + kHostMemoryType * type_stride, host_flags);
    (void)m.write_u32(types + kHostMemoryType * type_stride + sizeof(u32), placement ? 1u : 0u);
    (void)m.write_u32(props + l::PhysicalDeviceMemoryProperties_memoryHeapCount(wide), placement ? 2u : 1u);
    (void)m.write_u64(heaps, budget);
    (void)m.write_u32(heaps + sizeof(u64), l::heap_device_local);
    if (placement) {
        // Either use may take the whole working set.
        (void)m.write_u64(heaps + heap_stride, budget);
    }
}

// =============================================================================
// Images
// =============================================================================

void VulkanManager::impl_vkCreateImage(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex);
    // VkResult vkCreateImage(VkDevice, const VkImageCreateInfo*,
    //                        const VkAllocationCallbacks*, VkImage*)
    const u64 device = static_cast<u64>(m.arg_ptr(0));
    const GuestAddr info = m.arg_ptr(1);
    const GuestAddr out_image = m.arg_ptr(3);
    if (out_image == 0 || info == 0) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY)));
        return;
    }
    (void)m.write_u64(out_image, 0);
    if (!m_devices.contains(device)) {
        m.set_return(static_cast<u64>(static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED)));
        return;
    }
    const bool wide = m.cpu_is_64bit();
    const auto read = [&](l::Offset offset) { return m.memory().read_u32(info + offset(wide)); };
    const auto type = read(l::ImageCreateInfo_sType);
    const auto chain = m.read_ptr(info + l::ImageCreateInfo_pNext(wide));
    const auto flags = read(l::ImageCreateInfo_flags);
    const auto image_type = read(l::ImageCreateInfo_imageType);
    const auto format = read(l::ImageCreateInfo_format);
    const auto mips = read(l::ImageCreateInfo_mipLevels);
    const auto layers = read(l::ImageCreateInfo_arrayLayers);
    const auto samples = read(l::ImageCreateInfo_samples);
    const auto tiling = read(l::ImageCreateInfo_tiling);
    const auto usage = read(l::ImageCreateInfo_usage);
    const auto initial = read(l::ImageCreateInfo_initialLayout);
    const auto extent = info + l::ImageCreateInfo_extent(wide);
    const auto width = m.memory().read_u32(extent + l::Extent3D_width(wide));
    const auto height = m.memory().read_u32(extent + l::Extent3D_height(wide));
    const auto depth = m.memory().read_u32(extent + l::Extent3D_depth(wide));
    m.set_return(l::validation_failed);
    if (!type || !chain || !flags || !image_type || !format || !mips || !layers || !samples || !tiling ||
        !usage || !initial || !width || !height || !depth || type.value() != l::ImageCreateInfo_type) {
        return;
    }
    // VUID-VkImageCreateInfo-pNext-pNext: core 1.1/1.2 and VK_KHR_swapchain
    // structures are processed; those of extensions this device does not
    // expose (DRM format modifiers, NV dedicated allocation, compression
    // control, video profiles, ...) are skipped (spec "Valid Usage for
    // Structure Pointer Chains").
    std::vector<u32> view_formats;
    u32 stencil_usage = 0;
    u64 swapchain = 0;
    u32 chain_error = l::validation_failed;
    const bool walked = vulkan_chain::walk(m, chain.value(), [&](u32 kind, GuestAddr node) {
        if (kind == l::ImageFormatListCreateInfo_type) {
            // Vulkan 1.2: the formats views of this image will use.
            const auto count = m.memory().read_u32(node + l::ImageFormatListCreateInfo_viewFormatCount(wide));
            const auto list = m.read_ptr(node + l::ImageFormatListCreateInfo_pViewFormats(wide));
            if (!count || !list || (count.value() && !list.value()) || count.value() > 256) return false;
            for (u32 j = 0; j < count.value(); ++j) {
                const auto entry = m.memory().read_u32(list.value() + j * sizeof(u32));
                if (!entry) return false;
                view_formats.push_back(entry.value());
            }
        } else if (kind == l::ImageStencilUsageCreateInfo_type) {
            const auto usage = m.memory().read_u32(node + l::ImageStencilUsageCreateInfo_stencilUsage(wide));
            if (!usage || !usage.value()) return false;
            stencil_usage = usage.value();
        } else if (kind == l::ExternalMemoryImageCreateInfo_type) {
            // No external memory handle type is exported or imported.
            const auto handles = m.memory().read_u32(node + l::ExternalMemoryImageCreateInfo_handleTypes(wide));
            if (!handles) return false;
            if (handles.value()) {
                chain_error = static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED);
                return false;
            }
        } else if (kind == l::ImageSwapchainCreateInfoKHR_type) {
            // VK_KHR_swapchain (Vulkan 1.1 device groups): the image will be
            // bound to one of `swapchain`'s images.
            const auto handle = m.memory().read_u64(node + l::ImageSwapchainCreateInfoKHR_swapchain(wide));
            if (!handle) return false;
            swapchain = handle.value();
        }
        return true;
    });
    if (!walked) {
        m.set_return(chain_error);
        return;
    }
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    const u32 w = width.value(), h = height.value(), d = depth.value();
    const u32 levels = mips.value(), count = layers.value(), sample = samples.value();
    const u32 kind = image_type.value(), mode = tiling.value(), use = usage.value(), create = flags.value();
    // Structural valid usage (VUID-VkImageCreateInfo-*).
    if (!w || !h || !d || !levels || !count || !use || std::popcount(sample) != 1 ||
        (kind == l::image_type_1d && (h != 1 || d != 1)) || (kind == l::image_type_2d && d != 1) ||
        (kind == l::image_type_3d && count != 1) ||
        ((create & l::image_cube_compatible) && (kind != l::image_type_2d || w != h || count < 6)) ||
        (sample != l::sample_1 && (kind != l::image_type_2d || levels != 1 || (create & l::image_cube_compatible) ||
                                   mode != l::tiling_optimal)) ||
        (initial.value() != l::layout_undefined && initial.value() != l::layout_preinitialized) ||
        levels > static_cast<u32>(std::bit_width(std::max({w, h, d})))) {
        return;
    }
    // Capabilities: the same answer vkGetPhysicalDeviceImageFormatProperties gives.
    const auto* f = vf::find(format.value());
    const bool linear = mode == l::tiling_linear;
    const u32 features = f ? (linear ? f->linear : f->optimal) : 0;
    const u32 max2d = m_backend ? m_backend->max_texture_size() : 0;
    const u32 max_extent = kind == l::image_type_3d ? kMaxImageDimension3D : max2d;
    if (!f || f->pixel == ::vitreo::graphics::PixelFormat::Unknown || !features || !m_backend || !m_backend->available() ||
        (create & ~kSupportedImageFlags) || (use & ~kKnownUsage) ||
        (!(create & l::image_extended_usage) && !usage_allowed(features, use)) ||
        w > max_extent || h > max_extent || d > max_extent || count > kMaxImageArrayLayers ||
        (linear && (vf::is_depth_stencil(*f) || (create & l::image_cube_compatible))) ||
        ((create & l::image_2d_array_compatible) && kind != l::image_type_3d) ||
        ((create & l::image_block_texel_view) && (!vf::is_compressed(*f) || !(create & l::image_mutable_format))) ||
        (vf::is_depth_stencil(*f) && kind == l::image_type_3d) ||
        (vf::is_compressed(*f) && kind == l::image_type_3d && !compressed_volume_allowed(f->pixel)) ||
        ((create & l::image_mutable_format) && ::vitreo::graphics::is_emulated_storage(f->pixel)) ||
        (sample != l::sample_1 && !(sample & sample_count_mask(*m_backend)))) {
        {
            // One line per distinct refused combination, bounded.
            static std::mutex reported_mutex;
            static std::vector<std::array<u32, 6>> reported;
            const std::array<u32, 6> key{format.value(), kind, mode, use, create, sample};
            std::lock_guard reported_lock(reported_mutex);
            if (reported.size() < 64 && std::find(reported.begin(), reported.end(), key) == reported.end()) {
                reported.push_back(key);
                const char* reason =
                    !f ? "unknown format"
                    : f->pixel == ::vitreo::graphics::PixelFormat::Unknown ? "no backend format"
                    : !features ? "no features for tiling"
                    : (create & ~kSupportedImageFlags) ? "create flags"
                    : (use & ~kKnownUsage) ? "unknown usage"
                    : (!(create & l::image_extended_usage) && !usage_allowed(features, use)) ? "usage not in features"
                    : (w > max_extent || h > max_extent || d > max_extent || count > kMaxImageArrayLayers) ? "extent"
                    : (linear && (vf::is_depth_stencil(*f) || (create & l::image_cube_compatible))) ? "linear shape"
                    : "shape/sample";
                std::fprintf(stderr,
                             "[vulkan] vkCreateImage FORMAT_NOT_SUPPORTED (%s): format=%u type=%u tiling=%u "
                             "usage=0x%x flags=0x%x %ux%ux%u mips=%u layers=%u samples=%u "
                             "features=0x%x known_fmt=%u\n",
                             reason, format.value(), kind, mode, use, create, w, h, d, levels, count, sample,
                             features, f ? 1u : 0u);
            }
        }
        m.set_return(static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED));
        return;
    }
    if (initial.value() == l::layout_preinitialized && !linear) return;
    // VUID-VkImageCreateInfo-pNext-04737/06722: listed view formats are the
    // image's own or, for a mutable image, compatible ones -- for a
    // BLOCK_TEXEL_VIEW_COMPATIBLE image also uncompressed formats of the
    // compressed block's size.
    for (const u32 listed : view_formats) {
        const auto* other = vf::find(listed);
        if (!other) return;
        if (listed == f->vk) continue;
        const bool block_texel = (create & l::image_block_texel_view) && vf::is_compressed(*f) &&
                                 !vf::is_compressed(*other) && other->block_bytes == f->block_bytes;
        if (!(create & l::image_mutable_format) || !(vf::view_compatible(*f, *other) || block_texel)) return;
        // A listed view whose storage cannot alias this image's is refused
        // here rather than at vkCreateImageView.
        if (!storage_reinterpretable(*f, *other)) {
            if (log_refusal()) {
                std::fprintf(stderr,
                             "[vulkan] vkCreateImage FORMAT_NOT_SUPPORTED (view format storage): format=%u "
                             "listed=%u usage=0x%x flags=0x%x\n",
                             format.value(), listed, use, create);
            }
            m.set_return(static_cast<u32>(VK_ERROR_FORMAT_NOT_SUPPORTED));
            return;
        }
    }
    // VkImageStencilUsageCreateInfo applies to the stencil aspect only; a
    // format without stencil ignores it (VUID-VkImageCreateInfo-format-02795..
    // 02798 and -02538 bind it only for depth/stencil formats).
    if (!vf::has_stencil(*f)) stencil_usage = 0;
    if (stencil_usage) {
        const u32 ds = l::image_depth_attachment, transient = l::image_transient;
        if ((stencil_usage & ~kKnownUsage) || !usage_allowed(features, stencil_usage) ||
            // VUID-VkImageCreateInfo-format-02795/02796 and -02797/02798.
            ((use & ds) != 0) != ((stencil_usage & ds) != 0) ||
            ((use & transient) != 0) != ((stencil_usage & transient) != 0) ||
            // VUID-VkImageStencilUsageCreateInfo-stencilUsage-02539.
            ((stencil_usage & transient) &&
             (stencil_usage & ~(transient | ds | l::image_input_attachment))) ||
            // VUID-VkImageCreateInfo-format-02538 (no multisample storage).
            ((stencil_usage & l::image_storage) && sample != l::sample_1)) return;
    }
    // VUID-VkImageSwapchainCreateInfoKHR-swapchain-00995: the creation
    // parameters are the swapchain's images' own.
    if (swapchain) {
        const auto chain_it = m_swapchains.find(swapchain);
        if (chain_it == m_swapchains.end() || chain_it->second->device != device ||
            chain_it->second->images.empty()) return;
        const auto model = m_images.find(chain_it->second->images.front());
        if (model == m_images.end()) return;
        const auto& s = model->second;
        if (kind != l::image_type_2d || format.value() != s.vk_format || w != s.width || h != s.height ||
            d != 1 || levels != 1 || count != s.array_layers || sample != l::sample_1 || linear ||
            use != s.usage || create != s.flags) return;
    }

    ImageState image;
    image.device = device;
    image.width = w;
    image.height = h;
    image.depth = d;
    image.image_type = kind;
    image.mip_levels = levels;
    image.array_layers = count;
    image.samples = sample;
    image.flags = create;
    image.vk_format = format.value();
    image.format = f;
    image.pixel_format = f->pixel;
    image.usage = use;
    image.stencil_usage = stencil_usage ? stencil_usage : use;
    image.swapchain_binding = swapchain;
    image.linear_tiling = linear;
    image.mutable_format = (create & l::image_mutable_format) != 0;
    image.layouts.assign(static_cast<usize>(levels) * count, initial.value());
    if (linear) {
        // A row-major layout the guest maps: 256-byte rows (Metal's linear
        // texture row alignment on Apple GPUs). Levels follow one another,
        // each holding its array layers (or depth slices) in turn.
        image.linear_shadow = kind != l::image_type_2d || levels != 1 || count != 1;
        if (image.linear_shadow) m_linear_shadow_used = true;
        u64 at = 0;
        for (u32 level = 0; level < levels; ++level) {
            const u32 lw = std::max(1u, w >> level), lh = std::max(1u, h >> level), ld = std::max(1u, d >> level);
            ImageState::LinearLevel entry;
            entry.offset = at;
            entry.row_pitch = ((u64{lw} + f->block_width - 1) / f->block_width * f->block_bytes + 255) & ~u64{255};
            entry.depth_pitch = entry.row_pitch * ((u64{lh} + f->block_height - 1) / f->block_height);
            entry.array_pitch = entry.depth_pitch * ld;
            image.linear_levels.push_back(entry);
            at += (entry.array_pitch * count + 255) & ~u64{255};
        }
        image.memory_size = at;
        image.memory_alignment = 256;
        image.memory_type_bits = 1u << kHostMemoryType;
    } else {
        // The same description vkBindImageMemory places (shape_of).
        const bool placed = place(*m_backend, shape_of(image), image.memory_size, image.memory_alignment);
        if (!placed) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vulkan-1!vkCreateImage: backend cannot place format %u in a heap\n",
                         format.value());
            m.set_return(l::out_of_device_memory);
            return;
        }
        image.memory_type_bits = 1u << kPrivateMemoryType;
        // The host type's heap is a shared placement heap, so an optimal
        // image may live there too, as desktop drivers allow; requirements
        // are per image, so they cover placement in either heap.
        u64 shared_size = 0, shared_alignment = 0;
        if (place(*m_backend, shape_of(image), shared_size, shared_alignment,
                  ::vitreo::graphics::BackendHeapStorage::Shared)) {
            image.memory_size = std::max(image.memory_size, shared_size);
            image.memory_alignment = std::max(image.memory_alignment, shared_alignment);
            image.memory_type_bits |= 1u << kHostMemoryType;
        }
    }
    if (image.memory_size > m_backend->max_buffer_length()) {
        m.set_return(l::out_of_device_memory);
        return;
    }
    const u64 handle = allocate_handle();
    m_images.add(handle, std::move(image));
    (void)m.write_u64(out_image, handle);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkGetImageMemoryRequirements(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex);
    usize index = 1;
    const u64 image = read_handle64(m, index);
    const GuestAddr out_requirements = static_cast<GuestAddr>(m.arg(index));
    if (out_requirements == 0) return;
    const auto it = m_images.find(image);
    if (it == m_images.end() || it->second.device != m.arg_ptr(0) || it->second.swapchain) return;
    write_memory_requirements(m, out_requirements, it->second.memory_size, it->second.memory_alignment,
                              it->second.memory_type_bits);
}

u32 VulkanManager::bind_image_memory(u64 device, u64 image, u64 memory_handle, u64 offset) {
    auto image_it = m_images.find(image);
    auto memory_it = m_allocations.find(memory_handle);
    if (image_it == m_images.end() || memory_it == m_allocations.end() ||
        image_it->second.device != device || memory_it->second.device != device) {
        return l::validation_failed;
    }
    auto& state = image_it->second;
    auto& memory = memory_it->second;
    if (memory.dedicated_buffer || (memory.dedicated_image && (memory.dedicated_image != image || offset))) {
        return l::validation_failed;
    }
    // VUID-vkBindImageMemory-image-01044 / memory-01047 / memoryOffset-01048.
    // VUID-VkBindImageMemoryInfo-image-01630 / vkBindImageMemory-image-01445
    // analogue: an image created for a swapchain binds only to it.
    if (state.bound || state.swapchain || state.swapchain_binding || !(state.memory_type_bits & (1u << memory.type)) ||
        !state.memory_alignment || offset % state.memory_alignment || offset > memory.size ||
        state.memory_size > memory.size - offset || !memory.heap) {
        return l::validation_failed;
    }
    // The description vkCreateImage sized (shape_of).
    const TextureShape shape = shape_of(state);
    if (state.image_type == l::image_type_3d) {
        ::vitreo::graphics::BackendTexture3DDesc desc = texture_3d_desc(shape);
        if (!state.linear_shadow) {
            desc.heap = memory.heap.get();
            desc.heap_offset = offset;
        }
        state.texture3d = m_backend->create_texture_3d(desc, nullptr, 0, 0);
        if (!state.texture3d || !state.texture3d->valid()) {
            state.texture3d.reset();
            return l::out_of_device_memory;
        }
    } else {
        ::vitreo::graphics::BackendTexture2DDesc desc = texture_2d_desc(shape);
        if (state.linear_shadow) {
            state.texture = m_backend->create_texture_2d(desc, nullptr, 0);
        } else if (state.linear_tiling) {
            const u64 row_pitch = (u64{state.width} * state.format->block_bytes + 255) & ~u64{255};
            state.texture = m_backend->create_linear_texture_2d(desc, *memory.heap, offset, row_pitch);
        } else {
            desc.heap = memory.heap.get();
            desc.heap_offset = offset;
            state.texture = m_backend->create_texture_2d(desc, nullptr, 0);
        }
        if (!state.texture || !state.texture->valid()) {
            state.texture.reset();
            return l::out_of_device_memory;
        }
    }
    note_bound_image(memory, offset, offset + state.memory_size);
    state.bound_memory = memory_handle;
    state.bound_offset = offset;
    state.bound = true;
    return VK_SUCCESS;
}

// =============================================================================
// Image views
// =============================================================================

void VulkanManager::impl_vkCreateImageView(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex);
    const auto device = m.arg_ptr(0);
    const GuestAddr info = m.arg_ptr(1);
    const GuestAddr out_view = m.arg_ptr(3);
    m.set_return(l::validation_failed);
    if (!out_view || !info || !m_devices.contains(device)) return;
    (void)m.write_u64(out_view, 0);
    const bool wide = m.cpu_is_64bit();
    const auto type = m.memory().read_u32(info + l::ImageViewCreateInfo_sType(wide));
    const auto next = m.read_ptr(info + l::ImageViewCreateInfo_pNext(wide));
    const auto flags = m.memory().read_u32(info + l::ImageViewCreateInfo_flags(wide));
    const auto image = m.memory().read_u64(info + l::ImageViewCreateInfo_image(wide));
    const auto view_type = m.memory().read_u32(info + l::ImageViewCreateInfo_viewType(wide));
    const auto format = m.memory().read_u32(info + l::ImageViewCreateInfo_format(wide));
    if (!type || !next || !flags || !image || !view_type || !format ||
        type.value() != l::ImageViewCreateInfo_type || flags.value()) return;
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    const auto parent = m_images.find(image.value());
    if (parent == m_images.end() || parent->second.device != device || !parent->second.bound) return;
    const auto& img = parent->second;
    const auto* image_format = img.format ? img.format : vf::find(img.vk_format);
    const auto* view_format = vf::find(format.value());
    if (!image_format || !view_format) return;

    ImageViewState view;
    view.device = device;
    view.image = image.value();
    view.format = format.value();
    view.view_type = view_type.value();
    // The view's implicit usage is that of the aspects it names (refpage
    // VkImageStencilUsageCreateInfo: stencilUsage for a stencil-only view,
    // the intersection for depth and stencil together).
    const auto range_aspect = m.memory().read_u32(info + l::ImageViewCreateInfo_subresourceRange(wide) +
                                                  l::ImageSubresourceRange_aspectMask(wide));
    if (!range_aspect) return;
    const u32 implicit_usage = vf::aspect_usage(img.usage, img.stencil_usage, range_aspect.value());
    view.usage = implicit_usage;
    // VUID-VkImageViewCreateInfo-pNext-pNext: VkImageViewUsageCreateInfo is
    // processed; VkSamplerYcbcrConversionInfo is invalid while
    // samplerYcbcrConversion is FALSE (no conversion object can exist); the
    // structures of extensions not exposed (ASTC decode mode, min LOD,
    // sliced 3D views, usage2, Metal object export) are skipped.
    const bool walked = vulkan_chain::walk(m, next.value(), [&](u32 kind, GuestAddr node) {
        if (kind == l::ImageViewUsageCreateInfo_type) {
            // maintenance2: the view's usage, a subset of the implicit one.
            const auto usage = m.memory().read_u32(node + l::ImageViewUsageCreateInfo_usage(wide));
            if (!usage || !usage.value() || (usage.value() & ~implicit_usage)) return false;
            view.usage = usage.value();
        } else if (kind == l::SamplerYcbcrConversionInfo_type) {
            return false;
        }
        return true;
    });
    if (!walked) return;

    // Format compatibility (VUID-VkImageViewCreateInfo-image-01761/-01583).
    const bool same = view_format->vk == image_format->vk;
    const bool block_texel = (img.flags & l::image_block_texel_view) && vf::is_compressed(*image_format) &&
                             !vf::is_compressed(*view_format) &&
                             view_format->block_bytes == image_format->block_bytes;
    if (!same && !(img.mutable_format && (vf::view_compatible(*image_format, *view_format) || block_texel))) return;
    // Metal reinterprets texels only between storages holding the guest's
    // bytes. vkCreateImage and the format query refuse MUTABLE_FORMAT on an
    // emulated format, and a format list naming an emulated view format; what
    // remains is a list-less mutable image of a native format viewed as an
    // emulated one (e.g. B8G8R8A8_UNORM as B8G8R8A8_UINT), whose bytes the
    // emulated storage would have to be transcoded from on every access.
    if (!same && !storage_reinterpretable(*image_format, *view_format)) {
        static std::once_flag once;
        std::call_once(once, [&] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vulkan-1!vkCreateImageView: format %u view of a format %u "
                                 "image (emulated-storage reinterpretation)\n", view_format->vk, image_format->vk);
        });
        m.set_return(l::unknown_error);
        return;
    }
    // The view's usage must be supported by the view format (extended usage).
    const u32 view_features = img.linear_tiling ? view_format->linear : view_format->optimal;
    if (!usage_allowed(view_features, view.usage & ~(l::image_transfer_src | l::image_transfer_dst))) return;

    // View type against image type (Vulkan spec, "Image and image view
    // parameter compatibility requirements").
    const u32 vt = view.view_type;
    const bool cube_view = vt == l::image_view_type_cube || vt == l::image_view_type_cube_array;
    bool type_ok = false;
    if (img.image_type == l::image_type_1d) {
        type_ok = vt == l::image_view_type_1d || vt == l::image_view_type_1d_array;
    } else if (img.image_type == l::image_type_2d) {
        type_ok = vt == l::image_view_type_2d || vt == l::image_view_type_2d_array ||
                  (cube_view && (img.flags & l::image_cube_compatible));
    } else if (img.image_type == l::image_type_3d) {
        // A 2D (array) view of a 3D image addresses its depth slices
        // (VUID-VkImageViewCreateInfo-image-06723/-06728). Its usage is not
        // limited here: sampling or storing through it is limited at
        // descriptor-write time (image2DViewOf3D).
        type_ok = vt == l::image_view_type_3d ||
                  ((vt == l::image_view_type_2d || vt == l::image_view_type_2d_array) &&
                   (img.flags & l::image_2d_array_compatible));
    }
    if (!type_ok) return;

    // Subresource range.
    const auto range = info + l::ImageViewCreateInfo_subresourceRange(wide);
    const auto aspect = m.memory().read_u32(range + l::ImageSubresourceRange_aspectMask(wide));
    const auto mip = m.memory().read_u32(range + l::ImageSubresourceRange_baseMipLevel(wide));
    const auto mips = m.memory().read_u32(range + l::ImageSubresourceRange_levelCount(wide));
    const auto layer = m.memory().read_u32(range + l::ImageSubresourceRange_baseArrayLayer(wide));
    const auto layers = m.memory().read_u32(range + l::ImageSubresourceRange_layerCount(wide));
    if (!aspect || !mip || !mips || !layer || !layers) return;
    const u32 image_aspects = vf::aspects(*image_format);
    if (!aspect.value() || (aspect.value() & ~image_aspects)) return;
    if (mip.value() >= img.mip_levels || !mips.value()) return;
    const u32 mip_count = mips.value() == l::remaining_mips ? img.mip_levels - mip.value() : mips.value();
    if (mip_count > img.mip_levels - mip.value()) return;
    // A 2D view of a 3D image addresses depth slices as layers.
    const u32 total_layers = img.image_type == l::image_type_3d && vt != l::image_view_type_3d
        ? std::max(1u, img.depth >> mip.value()) : img.array_layers;
    if (layer.value() >= total_layers || !layers.value()) return;
    const u32 layer_count = layers.value() == l::remaining_layers ? total_layers - layer.value() : layers.value();
    if (layer_count > total_layers - layer.value()) return;
    if ((vt == l::image_view_type_1d || vt == l::image_view_type_2d || vt == l::image_view_type_3d) && layer_count != 1) return;
    if (vt == l::image_view_type_cube && layer_count != 6) return;
    if (vt == l::image_view_type_cube_array && layer_count % 6) return;
    if (block_texel && mip_count != 1) return;
    // VUID-VkImageViewCreateInfo-image-04970: a 2D (array) view of a 3D
    // image names one mip level.
    if (img.image_type == l::image_type_3d && vt != l::image_view_type_3d && mip_count != 1) return;

    view.aspect = aspect.value();
    view.base_mip = mip.value();
    view.mip_count = mip_count;
    view.base_layer = layer.value();
    view.layer_count = layer_count;
    view.pixel_format = view_format->pixel;
    const auto components = info + l::ImageViewCreateInfo_components(wide);
    constexpr l::Offset swizzles[] = {l::ComponentMapping_r, l::ComponentMapping_g, l::ComponentMapping_b,
                                      l::ComponentMapping_a};
    for (usize i = 0; i < view.components.size(); ++i) {
        const auto swizzle = m.memory().read_u32(components + swizzles[i](wide));
        if (!swizzle || swizzle.value() > l::swizzle_alpha) return;
        view.components[i] = swizzle.value() == l::swizzle_identity ? l::swizzle_red + static_cast<u32>(i)
                                                                    : swizzle.value();
    }
    view.component_mapping = component_mapping(view.components, view_format->alpha_one);
    // What shaders read through descriptors, resolved here and not at each of
    // the many writes that name the view.
    constexpr u32 shader_usage = l::image_sampled | l::image_storage | l::image_input_attachment;
    if ((view.usage & shader_usage) && img.image_type != l::image_type_3d && img.texture) {
        if (const auto desc = shader_view_desc(view, img)) {
            view.prepared = img.texture->prepare_shader_view(*desc, view.mip_count != 1, /*capture_gpu_id=*/true);
            view.prepared_from = img.texture.get();
            view.prepared_storage = img.texture->storage_generation();
        }
    }
    view.record = {m_shader_resources, device};
    const u64 handle = view.record.handle();
    if (handle == 0) {
        m.set_return(static_cast<u32>(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    if (view.usage & shader_usage) describe_view(view, img);
    if (m.write_u64(out_view, handle).is_err()) return;
    m_image_views.add(handle, std::move(view));
    {
        std::lock_guard guard(m_view_lists_lock);
        parent->second.views.push_back(handle);
    }
    m.set_return(VK_SUCCESS);
}

} // namespace vitreo::winapi::vulkan
