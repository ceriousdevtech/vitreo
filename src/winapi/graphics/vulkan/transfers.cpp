// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/format_converter.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/formats.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/warn_once.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>

/// @file transfers.cpp
/// @brief Buffer/image copies, image clears, vkCmdClearAttachments and
/// vkCmdResolveImage.
///
/// Contract: Vulkan spec "Copy Commands" (vkCmdCopyBufferToImage,
/// vkCmdCopyImageToBuffer, vkCmdCopyImage and "Copying Data Between Buffers
/// and Images": bufferRowLength / bufferImageHeight in texels, whole texel
/// blocks for compressed formats, one aspect per region with the depth and
/// stencil buffer layouts of "Depth/Stencil formats"), "Clear Commands"
/// (vkCmdClearColorImage, vkCmdClearDepthStencilImage, vkCmdClearAttachments)
/// and vkCmdResolveImage.
///
/// Depth formats Metal stores as 32-bit float (X8_D24_UNORM_PACK32,
/// D24_UNORM_S8_UINT, D16_UNORM_S8_UINT) keep the Vulkan buffer encoding of
/// their depth aspect through a GPU codec (run_depth_codec) between the
/// plane copy and the guest's rows.

namespace vitreo::winapi::inline vulkan {
namespace {
namespace l = vulkan_instance_layout;
namespace vf = vulkan_formats;
using vulkan_args::read_handle64;

using vulkan_diag::warn_once;

struct Layers {
    u32 aspect{0}, mip{0}, layer{0}, count{0};
};

bool read_layers(Marshaler& m, GuestAddr at, Layers& out) {
    const bool wide = m.cpu_is_64bit();
    const auto aspect = m.memory().read_u32(at + l::ImageSubresourceLayers_aspectMask(wide));
    const auto mip = m.memory().read_u32(at + l::ImageSubresourceLayers_mipLevel(wide));
    const auto layer = m.memory().read_u32(at + l::ImageSubresourceLayers_baseArrayLayer(wide));
    const auto count = m.memory().read_u32(at + l::ImageSubresourceLayers_layerCount(wide));
    if (!aspect || !mip || !layer || !count) return false;
    out = {aspect.value(), mip.value(), layer.value(), count.value()};
    return true;
}

bool read_offset(Marshaler& m, GuestAddr at, std::array<i32, 3>& out) {
    const bool wide = m.cpu_is_64bit();
    const auto x = m.memory().read_u32(at + l::Offset3D_x(wide));
    const auto y = m.memory().read_u32(at + l::Offset3D_y(wide));
    const auto z = m.memory().read_u32(at + l::Offset3D_z(wide));
    if (!x || !y || !z) return false;
    out = {static_cast<i32>(x.value()), static_cast<i32>(y.value()), static_cast<i32>(z.value())};
    return true;
}

bool read_extent(Marshaler& m, GuestAddr at, std::array<u32, 3>& out) {
    const bool wide = m.cpu_is_64bit();
    const auto w = m.memory().read_u32(at + l::Extent3D_width(wide));
    const auto h = m.memory().read_u32(at + l::Extent3D_height(wide));
    const auto d = m.memory().read_u32(at + l::Extent3D_depth(wide));
    if (!w || !h || !d) return false;
    out = {w.value(), h.value(), d.value()};
    return true;
}

/// Bytes of one element of `aspect` in a buffer (spec "Depth/stencil formats":
/// the depth aspect of D16 is 2 bytes, of D24 and D32 4 bytes; stencil 1).
u32 aspect_element_bytes(const vf::Format& f, u32 aspect) {
    if (aspect == l::aspect_color) return f.block_bytes;
    if (aspect == l::aspect_stencil) return 1;
    switch (f.vk) {
    case l::vkformat_d16_unorm:
    case 128:  // VK_FORMAT_D16_UNORM_S8_UINT
        return 2;
    default:
        return 4;
    }
}

/// The depth aspect's buffer encoding differs from its float storage.
enum class DepthCodec { None, Unorm24, Unorm16 };
DepthCodec depth_codec(const vf::Format& f) {
    if (f.vk == l::vkformat_x8_d24_unorm_pack32 || f.vk == l::vkformat_d24_unorm_s8_uint) return DepthCodec::Unorm24;
    if (f.vk == 128) return DepthCodec::Unorm16;  // D16_UNORM_S8_UINT stored as D32Float_S8Uint
    return DepthCodec::None;
}

} // namespace

// ---- Buffer <-> image ---------------------------------------------------

void VulkanManager::impl_vkCmdCopyBufferToImage(Marshaler& m) { record_buffer_image_copy(m, true); }
void VulkanManager::impl_vkCmdCopyImageToBuffer(Marshaler& m) { record_buffer_image_copy(m, false); }

void VulkanManager::record_buffer_image_copy(Marshaler& m, bool to_image) {
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    // VUID-vkCmdCopyBufferToImage-renderpass: outside a render pass.
    if (state.active_pass) return;

    // (cb, srcBuffer, dstImage, dstImageLayout, count, pRegions) or
    // (cb, srcImage, srcImageLayout, dstBuffer, count, pRegions).
    usize index = 1;
    const u64 first = read_handle64(m, index);
    const u32 source_layout = to_image ? 0 : m.arg32(index++);
    const u64 second = read_handle64(m, index);
    const u32 image_layout = to_image ? m.arg32(index++) : source_layout;
    const auto count = m.arg32(index++);
    const auto regions = m.arg_ptr(index);
    const auto buffer = m_buffers.find(to_image ? first : second);
    const auto image = m_images.find(to_image ? second : first);
    if (buffer == m_buffers.end() || image == m_images.end() || !count || !regions ||
        buffer->second.device != state.device || image->second.device != state.device || !buffer->second.bound ||
        !image->second.bound ||
        !(buffer->second.usage & (to_image ? l::buffer_transfer_src : l::buffer_transfer_dst)) ||
        !((image->second.usage | image->second.stencil_usage) &
          (to_image ? l::image_transfer_dst : l::image_transfer_src)) ||
        (image_layout != l::layout_general &&
         image_layout != (to_image ? l::layout_transfer_dst : l::layout_transfer_src))) return;
    // VUID-vkCmdCopyBufferToImage-dstImage-07973: single-sampled.
    auto& texture = image->second;
    if (texture.samples != 1 || !texture.format) return;
    const auto memory = m_allocations.find(buffer->second.bound_memory);
    if (memory == m_allocations.end() || !memory->second.heap || !memory->second.heap->buffer()) return;
    auto* storage = memory->second.heap->buffer();
    const auto& format = *texture.format;
    const bool wide = m.cpu_is_64bit();
    const bool volume = texture.image_type == l::image_type_3d;

    struct Copy {
        Layers layers;
        std::array<i32, 3> origin;
        std::array<u32, 3> extent;
        u64 offset, row_pitch, image_pitch;
        u64 bytes;  ///< Of the buffer, from `offset`.
        u32 element;
    };
    std::vector<Copy> copies;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr region = regions + u64{i} * l::BufferImageCopy_size(wide);
        const auto offset = m.memory().read_u64(region + l::BufferImageCopy_bufferOffset(wide));
        const auto row_length = m.memory().read_u32(region + l::BufferImageCopy_bufferRowLength(wide));
        const auto image_height = m.memory().read_u32(region + l::BufferImageCopy_bufferImageHeight(wide));
        Copy c{};
        if (!offset || !row_length || !image_height ||
            !read_layers(m, region + l::BufferImageCopy_imageSubresource(wide), c.layers) ||
            !read_offset(m, region + l::BufferImageCopy_imageOffset(wide), c.origin) ||
            !read_extent(m, region + l::BufferImageCopy_imageExtent(wide), c.extent)) return;
        // VUID-VkBufferImageCopy-aspectMask-00212 (one aspect) and
        // vkCmdCopyBufferToImage-aspectMask-00211 (an aspect of the format).
        if (!std::has_single_bit(c.layers.aspect) || !(c.layers.aspect & vf::aspects(format))) return;
        // VUID-vkCmdCopyBufferToImage-dstImage-00177 / ImageToBuffer-srcImage-00186
        // through the aspect's usage (a separate stencilUsage governs stencil).
        if (!(vf::aspect_usage(texture.usage, texture.stencil_usage, c.layers.aspect) &
              (to_image ? l::image_transfer_dst : l::image_transfer_src))) return;
        if (c.layers.mip >= texture.mip_levels || !c.layers.count) return;
        const u32 layer_count = c.layers.count == l::remaining_layers ? texture.array_layers - c.layers.layer
                                                                       : c.layers.count;
        if (c.layers.layer >= texture.array_layers || layer_count > texture.array_layers - c.layers.layer) return;
        c.layers.count = layer_count;
        const u32 level_w = std::max(1u, texture.width >> c.layers.mip);
        const u32 level_h = std::max(1u, texture.height >> c.layers.mip);
        const u32 level_d = volume ? std::max(1u, texture.depth >> c.layers.mip) : 1u;
        const auto [x, y, z] = c.origin;
        const auto [w, h, d] = c.extent;
        // VUID-vkCmdCopyBufferToImage-pRegions-06218/-06219/-00200 and
        // VUID-VkBufferImageCopy-imageExtent-06659..: inside the level.
        if (x < 0 || y < 0 || z < 0 || !w || !h || !d || static_cast<u32>(x) >= level_w ||
            w > level_w - static_cast<u32>(x) || static_cast<u32>(y) >= level_h || h > level_h - static_cast<u32>(y) ||
            static_cast<u32>(z) >= level_d || d > level_d - static_cast<u32>(z)) return;
        // VUID-VkBufferImageCopy-imageOffset/-bufferRowLength block rules.
        const u32 bw = format.block_width, bh = format.block_height;
        if (x % bw || y % bh || (w % bw && x + w != level_w) || (h % bh && y + h != level_h) ||
            row_length.value() % bw || image_height.value() % bh) return;
        if ((row_length.value() && row_length.value() < w) || (image_height.value() && image_height.value() < h)) {
            return;
        }
        c.element = aspect_element_bytes(format, c.layers.aspect);
        // VUID-vkCmdCopyBufferToImage-bufferOffset-07737/-07978: a multiple of
        // the element (4 for depth/stencil aspects).
        const u32 offset_align = c.layers.aspect == l::aspect_color ? c.element : 4u;
        if (offset.value() % offset_align) return;
        const u64 row_blocks = (u64{row_length.value() ? row_length.value() : w} + bw - 1) / bw;
        const u64 rows = (u64{image_height.value() ? image_height.value() : h} + bh - 1) / bh;
        c.row_pitch = row_blocks * c.element;
        c.image_pitch = rows * c.row_pitch;
        const u64 last_rows = (u64{h} + bh - 1) / bh;
        const u64 slices = volume ? d : layer_count;
        const u64 span = (slices - 1) * c.image_pitch + (last_rows - 1) * c.row_pitch +
                         ((u64{w} + bw - 1) / bw) * c.element;
        if (offset.value() > buffer->second.size || span > buffer->second.size - offset.value()) return;
        c.offset = buffer->second.bound_offset + offset.value();
        c.bytes = span;
        copies.push_back(c);
    }

    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return;
    for (const auto& c : copies) {
        const auto [x, y, z] = c.origin;
        const auto [w, h, d] = c.extent;
        const bool color = c.layers.aspect == l::aspect_color;
        if (volume) {
            if (!texture.texture3d ||
                !m_backend->copy_texture_3d_buffer_region(texture.texture3d.get(), c.layers.mip, x, y, z, w, h, d,
                                                          storage, c.offset, c.row_pitch, c.image_pitch, to_image)) {
                warn_once("buffer-image copy: backend refused a 3D region");
                return;
            }
        } else if (color) {
            if (!texture.texture) return;
            for (u32 layer = 0; layer < c.layers.count; ++layer) {
                const u64 at = c.offset + u64{layer} * c.image_pitch;
                if (!m_backend->copy_texture_buffer_region(texture.texture.get(), c.layers.mip, c.layers.layer + layer,
                                                           x, y, w, h, storage, at, c.row_pitch, to_image)) {
                    warn_once("buffer-image copy: backend refused a colour region");
                    return;
                }
            }
        } else {
            if (!texture.texture) return;
            const bool stencil = c.layers.aspect == l::aspect_stencil;
            const DepthCodec codec = stencil ? DepthCodec::None : depth_codec(format);
            for (u32 layer = 0; layer < c.layers.count; ++layer) {
                const u64 at = c.offset + u64{layer} * c.image_pitch;
                const u32 slice = c.layers.layer + layer;
                if (codec == DepthCodec::None) {
                    if (!m_backend->copy_texture_plane_buffer_region(texture.texture.get(), stencil, c.layers.mip,
                                                                     slice, x, y, w, h, storage, at, c.row_pitch,
                                                                     to_image)) {
                        warn_once("buffer-image copy: backend refused a depth/stencil plane");
                        return;
                    }
                    continue;
                }
                // Through tight scratch: float plane <-> codec <-> guest rows.
                const u32 texels = w * h;
                const u64 packed_row = u64{w} * c.element;
                const auto floats = upload(state, usize{texels} * 4);
                const auto packed = upload(state, static_cast<usize>(packed_row * h + 4));
                if (!floats || !packed) return;
                const u32 encode = codec == DepthCodec::Unorm24 ? 0u : 2u;
                if (to_image) {
                    for (u32 row = 0; row < h; ++row) {
                        if (!m_backend->copy_buffer_region(packed->buffer, packed->offset + row * packed_row, storage,
                                                           at + row * c.row_pitch, packed_row)) return;
                    }
                    if (!run_depth_codec(*packed, *floats, texels, encode + 1) ||
                        !m_backend->copy_texture_plane_buffer_region(texture.texture.get(), false, c.layers.mip, slice,
                                                                     x, y, w, h, floats->buffer, floats->offset,
                                                                     u64{w} * 4, true)) return;
                } else {
                    if (!m_backend->copy_texture_plane_buffer_region(texture.texture.get(), false, c.layers.mip, slice,
                                                                     x, y, w, h, floats->buffer, floats->offset,
                                                                     u64{w} * 4, false) ||
                        !run_depth_codec(*floats, *packed, texels, encode)) return;
                    for (u32 row = 0; row < h; ++row) {
                        if (!m_backend->copy_buffer_region(storage, at + row * c.row_pitch, packed->buffer,
                                                           packed->offset + row * packed_row, packed_row)) return;
                    }
                }
            }
        }
        for (u32 layer = 0; layer < (volume ? 1u : c.layers.count); ++layer) {
            state.recording->images.push_back({image->first, image_layout, image_layout, false, c.layers.mip,
                                    volume ? 0u : c.layers.layer + layer});
        }
    }
    for (const auto& c : copies) {
        const u64 at = c.offset - buffer->second.bound_offset;
        state.recording->buffers.push_back({buffer->first, at, at + c.bytes});
    }
    state.recording_failed = false;
}

// ---- Image -> image -------------------------------------------------------

void VulkanManager::impl_vkCmdCopyImage(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    if (state.active_pass) return;
    // (cb, srcImage, srcImageLayout, dstImage, dstImageLayout, count, pRegions)
    usize index = 1;
    const auto source = m_images.find(read_handle64(m, index));
    const u32 source_layout = m.arg32(index++);
    const auto destination = m_images.find(read_handle64(m, index));
    const u32 destination_layout = m.arg32(index++);
    const u32 count = m.arg32(index++);
    const GuestAddr regions = m.arg_ptr(index);
    const auto usable = [&](const auto& it, u32 usage) {
        return it != m_images.end() && it->second.device == state.device && it->second.bound &&
               it->second.format && ((it->second.usage | it->second.stencil_usage) & usage);
    };
    if (!count || !regions || !usable(source, l::image_transfer_src) || !usable(destination, l::image_transfer_dst) ||
        (source_layout != l::layout_general && source_layout != l::layout_transfer_src) ||
        (destination_layout != l::layout_general && destination_layout != l::layout_transfer_dst)) return;
    auto& src = source->second;
    auto& dst = destination->second;
    const auto& sf = *src.format;
    const auto& df = *dst.format;
    // VUID-vkCmdCopyImage-srcImage-01548 (size-compatible colour formats,
    // identical depth/stencil formats) and -srcImage-00136 (sample counts).
    const bool depth = vf::is_depth_stencil(sf) || vf::is_depth_stencil(df);
    if (src.samples != dst.samples || (depth && sf.vk != df.vk) || (!depth && sf.block_bytes != df.block_bytes)) {
        return;
    }
    const bool wide = m.cpu_is_64bit();
    const bool src_3d = src.image_type == l::image_type_3d, dst_3d = dst.image_type == l::image_type_3d;
    struct Copy {
        Layers s, d;
        std::array<i32, 3> so, dof;
        std::array<u32, 3> extent;
    };
    std::vector<Copy> copies;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr region = regions + u64{i} * l::ImageCopy_size(wide);
        Copy c{};
        if (!read_layers(m, region + l::ImageCopy_srcSubresource(wide), c.s) ||
            !read_layers(m, region + l::ImageCopy_dstSubresource(wide), c.d) ||
            !read_offset(m, region + l::ImageCopy_srcOffset(wide), c.so) ||
            !read_offset(m, region + l::ImageCopy_dstOffset(wide), c.dof) ||
            !read_extent(m, region + l::ImageCopy_extent(wide), c.extent)) return;
        if (c.s.count == l::remaining_layers) c.s.count = src.array_layers - std::min(c.s.layer, src.array_layers);
        if (c.d.count == l::remaining_layers) c.d.count = dst.array_layers - std::min(c.d.layer, dst.array_layers);
        // VUID-VkImageCopy-aspectMask-00137, vkCmdCopyImage-aspectMask-00142/-00143.
        if (c.s.aspect != c.d.aspect || !c.s.aspect || (c.s.aspect & ~vf::aspects(sf)) ||
            (c.d.aspect & ~vf::aspects(df)) || c.s.mip >= src.mip_levels || c.d.mip >= dst.mip_levels) return;
        // VUID-vkCmdCopyImage-aspect-06662..06665: the aspect's usage.
        if (!(vf::aspect_usage(src.usage, src.stencil_usage, c.s.aspect) & l::image_transfer_src) ||
            !(vf::aspect_usage(dst.usage, dst.stencil_usage, c.d.aspect) & l::image_transfer_dst)) return;
        // Layers: equal counts between 2D images; a 3D side has one layer and
        // its depth extent matches the other side's layer count (maintenance1).
        const u32 slices = src_3d && dst_3d ? 1u : (src_3d ? c.d.count : c.s.count);
        if (src_3d && (c.s.layer || c.s.count != 1)) return;
        if (dst_3d && (c.d.layer || c.d.count != 1)) return;
        if (!src_3d && !dst_3d && c.s.count != c.d.count) return;
        if (src_3d != dst_3d && c.extent[2] != slices) return;
        if (!src_3d && (c.s.layer >= src.array_layers || c.s.count > src.array_layers - c.s.layer)) return;
        if (!dst_3d && (c.d.layer >= dst.array_layers || c.d.count > dst.array_layers - c.d.layer)) return;
        if (!c.extent[0] || !c.extent[1] || !c.extent[2]) return;
        // Bounds: the source box in source texels, the destination box in
        // destination texels (a compressed side counts blocks as texels of
        // the other: "Size-compatible" copies).
        const auto inside = [](const ImageState& im, const Layers& ly, const std::array<i32, 3>& o, u32 w, u32 h,
                               u32 d) {
            const u32 lw = std::max(1u, im.width >> ly.mip), lh = std::max(1u, im.height >> ly.mip);
            const u32 ld = im.image_type == l::image_type_3d ? std::max(1u, im.depth >> ly.mip) : 1u;
            return o[0] >= 0 && o[1] >= 0 && o[2] >= 0 && static_cast<u32>(o[0]) < lw && w <= lw - o[0] &&
                   static_cast<u32>(o[1]) < lh && h <= lh - o[1] && static_cast<u32>(o[2]) < ld && d <= ld - o[2];
        };
        const u32 sbw = sf.block_width, sbh = sf.block_height, dbw = df.block_width, dbh = df.block_height;
        const u32 blocks_w = (c.extent[0] + sbw - 1) / sbw, blocks_h = (c.extent[1] + sbh - 1) / sbh;
        const u32 dw = blocks_w * dbw, dh = blocks_h * dbh;
        if (c.so[0] % sbw || c.so[1] % sbh || c.dof[0] % dbw || c.dof[1] % dbh) return;
        if (!inside(src, c.s, c.so, c.extent[0], c.extent[1], src_3d ? c.extent[2] : 1u)) return;
        const u32 lw = std::max(1u, dst.width >> c.d.mip), lh = std::max(1u, dst.height >> c.d.mip);
        // A compressed destination box may end at the level edge mid-block.
        const u32 dw_clamped = std::min(dw, lw - std::min<u32>(lw, c.dof[0]));
        const u32 dh_clamped = std::min(dh, lh - std::min<u32>(lh, c.dof[1]));
        if (!inside(dst, c.d, c.dof, dw_clamped, dh_clamped, dst_3d ? c.extent[2] : 1u)) return;
        copies.push_back(c);
    }

    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return;
    for (const auto& c : copies) {
        const bool whole_aspects = c.s.aspect == vf::aspects(sf);
        const u32 slices = src_3d && dst_3d ? 1u : (src_3d ? c.d.count : c.s.count);
        for (u32 i = 0; i < slices; ++i) {
            ::vitreo::graphics::BackendTextureLocation from{}, to{};
            from.mip = c.s.mip;
            from.x = static_cast<unsigned>(c.so[0]);
            from.y = static_cast<unsigned>(c.so[1]);
            to.mip = c.d.mip;
            to.x = static_cast<unsigned>(c.dof[0]);
            to.y = static_cast<unsigned>(c.dof[1]);
            if (src_3d) {
                from.texture_3d = src.texture3d.get();
                from.z = static_cast<unsigned>(c.so[2]) + (dst_3d ? 0u : i);
            } else {
                from.texture_2d = src.texture.get();
                from.slice = c.s.layer + i;
            }
            if (dst_3d) {
                to.texture_3d = dst.texture3d.get();
                to.z = static_cast<unsigned>(c.dof[2]) + (src_3d ? 0u : i);
            } else {
                to.texture_2d = dst.texture.get();
                to.slice = c.d.layer + i;
            }
            const u32 copy_depth = src_3d && dst_3d ? c.extent[2] : 1u;
            if (whole_aspects) {
                if (!m_backend->copy_texture_elements(to, from, c.extent[0], c.extent[1], copy_depth)) {
                    warn_once("vkCmdCopyImage: backend refused a region");
                    return;
                }
                continue;
            }
            // One aspect of a combined depth/stencil image: through a buffer.
            const bool stencil = c.s.aspect == l::aspect_stencil;
            const u64 element = stencil ? 1 : 4;
            const auto scratch = upload(state, static_cast<usize>(element * c.extent[0] * c.extent[1]));
            if (!scratch || !src.texture || !dst.texture ||
                !m_backend->copy_texture_plane_buffer_region(src.texture.get(), stencil, from.mip, from.slice, from.x,
                                                             from.y, c.extent[0], c.extent[1], scratch->buffer,
                                                             scratch->offset, element * c.extent[0], false) ||
                !m_backend->copy_texture_plane_buffer_region(dst.texture.get(), stencil, to.mip, to.slice, to.x, to.y,
                                                             c.extent[0], c.extent[1], scratch->buffer,
                                                             scratch->offset, element * c.extent[0], true)) {
                warn_once("vkCmdCopyImage: backend refused a depth/stencil aspect");
                return;
            }
        }
        state.recording->images.push_back({source->first, source_layout, source_layout, false, c.s.mip, c.s.layer});
        state.recording->images.push_back({destination->first, destination_layout, destination_layout, false, c.d.mip, c.d.layer});
    }
    state.recording_failed = false;
}

// ---- Clears ----------------------------------------------------------------

namespace {
/// A subresource range resolved against an image (REMAINING counts applied).
struct Range {
    u32 aspect, mip, mips, layer, layers;
};
bool read_range(Marshaler& m, GuestAddr at, const VulkanManager::ImageStateView& image, Range& out) {
    const bool wide = m.cpu_is_64bit();
    const auto aspect = m.memory().read_u32(at + l::ImageSubresourceRange_aspectMask(wide));
    const auto mip = m.memory().read_u32(at + l::ImageSubresourceRange_baseMipLevel(wide));
    const auto mips = m.memory().read_u32(at + l::ImageSubresourceRange_levelCount(wide));
    const auto layer = m.memory().read_u32(at + l::ImageSubresourceRange_baseArrayLayer(wide));
    const auto layers = m.memory().read_u32(at + l::ImageSubresourceRange_layerCount(wide));
    if (!aspect || !mip || !mips || !layer || !layers) return false;
    out.aspect = aspect.value();
    out.mip = mip.value();
    out.layer = layer.value();
    // VUID-VkImageSubresourceRange-levelCount-01720 / layerCount-01721 and
    // vkCmdClear*Image-baseMipLevel-01470 / baseArrayLayer-01472.
    if (out.mip >= image.mip_levels || out.layer >= image.array_layers || !mips.value() || !layers.value()) return false;
    out.mips = mips.value() == l::remaining_mips ? image.mip_levels - out.mip : mips.value();
    out.layers = layers.value() == l::remaining_layers ? image.array_layers - out.layer : layers.value();
    return out.mips <= image.mip_levels - out.mip && out.layers <= image.array_layers - out.layer;
}
} // namespace

void VulkanManager::impl_vkCmdClearColorImage(Marshaler& m) { record_image_clear(m, false); }
void VulkanManager::impl_vkCmdClearDepthStencilImage(Marshaler& m) { record_image_clear(m, true); }

void VulkanManager::record_image_clear(Marshaler& m, bool depth_stencil) {
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    if (state.active_pass) return;
    // (cb, image, imageLayout, pColor / pDepthStencil, rangeCount, pRanges)
    usize index = 1;
    const auto image = m_images.find(read_handle64(m, index));
    const u32 image_layout = m.arg32(index++);
    const GuestAddr value_at = m.arg_ptr(index++);
    const u32 count = m.arg32(index++);
    const GuestAddr ranges = m.arg_ptr(index);
    if (image == m_images.end() || image->second.device != state.device || !image->second.bound ||
        !image->second.format || !((image->second.usage | image->second.stencil_usage) & l::image_transfer_dst) ||
        !count || !ranges || !value_at ||
        (image_layout != l::layout_general && image_layout != l::layout_transfer_dst)) return;
    auto& img = image->second;
    const auto& f = *img.format;
    // VUID-vkCmdClearColorImage-image-00007 (not compressed / depth),
    // vkCmdClearDepthStencilImage-image-00014 (a depth/stencil format).
    if (depth_stencil != vf::is_depth_stencil(f) || vf::is_compressed(f)) return;
    std::array<u32, 4> value{};
    if (m.memory().read_bytes(value_at, reinterpret_cast<Byte*>(value.data()), depth_stencil ? 8 : 16).is_err()) {
        return;
    }
    const bool wide = m.cpu_is_64bit();
    const ImageStateView view{img.mip_levels, img.image_type == l::image_type_3d ? 1u : img.array_layers};
    std::vector<Range> list;
    for (u32 i = 0; i < count; ++i) {
        Range r{};
        if (!read_range(m, ranges + u64{i} * l::ImageSubresourceRange_size(wide), view, r)) return;
        // VUID-vkCmdClearColorImage-aspectMask-02498 / ClearDepthStencil-02824..02826.
        if (depth_stencil ? (!r.aspect || (r.aspect & ~vf::aspects(f))) : r.aspect != l::aspect_color) return;
        // VUID-vkCmdClearDepthStencilImage-pRanges-02658/-02659/-02660 (and
        // ClearColorImage-image-00004): TRANSFER_DST in the aspect's usage.
        if (!(vf::aspect_usage(img.usage, img.stencil_usage, r.aspect) & l::image_transfer_dst)) return;
        list.push_back(r);
    }
    float depth = 0.0f;
    std::memcpy(&depth, &value[0], 4);
    // VUID-VkClearDepthStencilValue-depth-00022: within [0, 1].
    if (depth_stencil && !(depth >= 0.0f && depth <= 1.0f)) return;

    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return;
    // Colour clear values: float for float/normalized formats, uint/int for
    // integer formats. 32-bit integer channels are stored exactly
    // (fill_texels); narrower ones are exact through the float clear.
    std::array<float, 4> color{};
    for (usize c = 0; c < 4; ++c) {
        if (f.numeric == vf::Numeric::Uint) color[c] = static_cast<float>(value[c]);
        else if (f.numeric == vf::Numeric::Sint) color[c] = static_cast<float>(static_cast<i32>(value[c]));
        else std::memcpy(&color[c], &value[c], 4);
    }
    const u32 storage_bytes = ::vitreo::graphics::format_table(img.pixel_format).bytes_per_pixel;
    const bool exact_integer = vf::is_integer(f) && f.block_bytes >= 4 && f.block_bytes % 4 == 0 &&
                               f.block_bytes / 4 <= 4 && (f.block_bytes == 4 * (f.block_bytes / 4)) &&
                               (f.vk >= 98 && f.vk <= 109);  // R32..R32G32B32A32 UINT/SINT
    for (const auto& r : list) {
        for (u32 mip = r.mip; mip < r.mip + r.mips; ++mip) {
            bool ok = false;
            if (depth_stencil) {
                ok = img.texture &&
                     img.texture->clear_depth_stencil_aspects(depth, static_cast<u8>(value[1]),
                                                             (r.aspect & l::aspect_depth) != 0,
                                                             (r.aspect & l::aspect_stencil) != 0, mip, r.layer,
                                                             r.layers);
            } else if (img.image_type == l::image_type_3d) {
                const u32 slices = std::max(1u, img.depth >> mip);
                ok = img.texture3d && (exact_integer
                                           ? img.texture3d->fill_texels(value.data(), storage_bytes, mip, 0, 0, 0,
                                                                        std::max(1u, img.width >> mip),
                                                                        std::max(1u, img.height >> mip), slices)
                                           : img.texture3d->clear_render_target_slices(color, mip, 0, slices));
            } else if (img.texture) {
                ok = exact_integer ? img.texture->fill_texels(value.data(), storage_bytes, mip, r.layer, r.layers, 0, 0,
                                                              std::max(1u, img.width >> mip),
                                                              std::max(1u, img.height >> mip))
                                   : img.texture->clear_render_target_level(color, mip, r.layer, r.layers);
            }
            if (!ok) {
                warn_once(std::string(depth_stencil ? "vkCmdClearDepthStencilImage" : "vkCmdClearColorImage") +
                          ": backend refused the clear");
                return;
            }
            for (u32 layer = r.layer; layer < r.layer + r.layers; ++layer) {
                state.recording->images.push_back({image->first, image_layout, image_layout, false, mip, layer});
            }
        }
    }
    state.recording_failed = false;
}

void VulkanManager::impl_vkCmdClearAttachments(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    // (cb, attachmentCount, pAttachments, rectCount, pRects)
    const u32 attachment_count = m.arg32(1);
    const GuestAddr attachments = m.arg_ptr(2);
    const u32 rect_count = m.arg32(3);
    const GuestAddr rects = m.arg_ptr(4);
    const bool wide = m.cpu_is_64bit();
    ClearAttachmentsRequest request;
    bool ok = attachment_count && attachments && rect_count && rects;
    for (u32 i = 0; ok && i < rect_count; ++i) {
        const GuestAddr at = rects + u64{i} * l::ClearRect_size(wide);
        const auto x = m.memory().read_u32(at + l::ClearRect_rect(wide));
        const auto y = m.memory().read_u32(at + l::ClearRect_rect(wide) + 4);
        const auto w = m.memory().read_u32(at + l::ClearRect_rect(wide) + 8);
        const auto h = m.memory().read_u32(at + l::ClearRect_rect(wide) + 12);
        const auto layer = m.memory().read_u32(at + l::ClearRect_baseArrayLayer(wide));
        const auto layers = m.memory().read_u32(at + l::ClearRect_layerCount(wide));
        ok = x && y && w && h && layer && layers;
        if (ok) {
            request.rects.push_back({static_cast<i32>(x.value()), static_cast<i32>(y.value()), w.value(), h.value(),
                                     layer.value(), layers.value()});
        }
    }
    for (u32 i = 0; ok && i < attachment_count; ++i) {
        const GuestAddr at = attachments + u64{i} * l::ClearAttachment_size(wide);
        const auto aspect = m.memory().read_u32(at + l::ClearAttachment_aspectMask(wide));
        const auto color_index = m.memory().read_u32(at + l::ClearAttachment_colorAttachment(wide));
        ClearAttachmentsRequest::Attachment entry{};
        ok = aspect && color_index &&
             m.memory().read_bytes(at + l::ClearAttachment_clearValue(wide), reinterpret_cast<Byte*>(entry.value.data()),
                                   16).is_ok();
        if (ok) {
            entry.aspect = aspect.value();
            entry.color_index = color_index.value();
            request.attachments.push_back(entry);
        }
    }
    if (!ok) {
        state.recording_failed = true;
        return;
    }
    if (state.continue_pass) {
        state.deferred.push_back([this, request](CommandBufferState_& target) {
            return execute_clear_attachments(target, request);
        });
        return;
    }
    state.recording_failed = true;
    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (capture.active() && execute_clear_attachments(state, request)) state.recording_failed = false;
}

bool VulkanManager::execute_clear_attachments(CommandBufferState_& state, const ClearAttachmentsRequest& request) {
    const auto pass = m_render_passes.find(state.pass.pass);
    const auto fb = m_framebuffers.find(state.pass.framebuffer);
    // VUID-vkCmdClearAttachments-renderpass: inside a render pass instance.
    if (!state.active_pass || pass == m_render_passes.end() || fb == m_framebuffers.end()) return false;
    // What it clears is defined from here on, and the first draw loads it.
    state.pass.undefined = {};
    const auto& sub = pass->second.subpasses[state.pass.subpass];
    for (const auto& r : request.rects) {
        // VUID-vkCmdClearAttachments-rect-02682/-02683 (non-empty), -pRects-00016
        // (inside the render area), -pRects-06937 (layers of the framebuffer).
        if (!r.w || !r.h || !r.layers || r.x < state.pass.x || r.y < state.pass.y ||
            i64{r.x} + r.w > i64{state.pass.x} + state.pass.width ||
            i64{r.y} + r.h > i64{state.pass.y} + state.pass.height ||
            u64{r.layer} + r.layers > fb->second.layers) return false;
        // VUID-vkCmdClearAttachments-baseArrayLayer-00018: in a multiview
        // subpass each rectangle names layer 0 and clears every view.
        if (sub.view_mask && (r.layer != 0 || r.layers != 1)) return false;
    }
    for (const auto& a : request.attachments) {
        u32 attachment = l::attachment_unused;
        if (a.aspect & l::aspect_color) {
            // VUID-VkClearAttachment-aspectMask-00019: colour alone.
            if (a.aspect != l::aspect_color || a.color_index >= sub.colors.size()) return false;
            attachment = sub.colors[a.color_index].attachment;
        } else {
            if (!a.aspect || (a.aspect & ~(l::aspect_depth | l::aspect_stencil))) return false;
            attachment = sub.depth.attachment;
        }
        // An unused attachment is not cleared (spec "Clearing Attachments").
        if (attachment == l::attachment_unused) continue;
        for (const auto& r : request.rects) {
            if (sub.view_mask) {
                for (u32 view = 0; view < 32; ++view) {
                    if (!(sub.view_mask & (1u << view))) continue;
                    if (!clear_view_region(state.pass.views[attachment], a.aspect, a.value, static_cast<u32>(r.x),
                                           static_cast<u32>(r.y), r.w, r.h, view, 1)) return false;
                }
                continue;
            }
            if (!clear_view_region(state.pass.views[attachment], a.aspect, a.value, static_cast<u32>(r.x),
                                   static_cast<u32>(r.y), r.w, r.h, r.layer, r.layers)) {
                warn_once("vkCmdClearAttachments: backend refused the clear");
                return false;
            }
        }
    }
    return true;
}

// ---- Resolve ---------------------------------------------------------------

void VulkanManager::impl_vkCmdResolveImage(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    if (state.active_pass) return;
    // (cb, srcImage, srcImageLayout, dstImage, dstImageLayout, count, pRegions)
    usize index = 1;
    const auto source = m_images.find(read_handle64(m, index));
    const u32 source_layout = m.arg32(index++);
    const auto destination = m_images.find(read_handle64(m, index));
    const u32 destination_layout = m.arg32(index++);
    const u32 count = m.arg32(index++);
    const GuestAddr regions = m.arg_ptr(index);
    if (source == m_images.end() || destination == m_images.end() || !count || !regions ||
        source->second.device != state.device || destination->second.device != state.device ||
        !source->second.bound || !destination->second.bound || !source->second.texture ||
        !destination->second.texture || !source->second.format || !destination->second.format ||
        (source_layout != l::layout_general && source_layout != l::layout_transfer_src) ||
        (destination_layout != l::layout_general && destination_layout != l::layout_transfer_dst)) return;
    auto& src = source->second;
    auto& dst = destination->second;
    // VUID-vkCmdResolveImage-srcImage-00257/-dstImage-00259/-srcImage-01386:
    // multisampled colour into single-sampled of the same format.
    if (src.samples <= 1 || dst.samples != 1 || src.format->vk != dst.format->vk ||
        vf::is_depth_stencil(*src.format)) return;
    const bool wide = m.cpu_is_64bit();
    struct Resolve {
        Layers s, d;
        std::array<i32, 3> so, dof;
        std::array<u32, 3> extent;
    };
    std::vector<Resolve> list;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr at = regions + u64{i} * l::ImageResolve_size(wide);
        Resolve r{};
        if (!read_layers(m, at + l::ImageResolve_srcSubresource(wide), r.s) ||
            !read_layers(m, at + l::ImageResolve_dstSubresource(wide), r.d) ||
            !read_offset(m, at + l::ImageResolve_srcOffset(wide), r.so) ||
            !read_offset(m, at + l::ImageResolve_dstOffset(wide), r.dof) ||
            !read_extent(m, at + l::ImageResolve_extent(wide), r.extent)) return;
        if (r.s.count == l::remaining_layers) r.s.count = src.array_layers - std::min(r.s.layer, src.array_layers);
        if (r.d.count == l::remaining_layers) r.d.count = dst.array_layers - std::min(r.d.layer, dst.array_layers);
        // VUID-VkImageResolve-aspectMask-00266, -layerCount-08803.
        if (r.s.aspect != l::aspect_color || r.d.aspect != l::aspect_color || r.s.count != r.d.count ||
            r.s.mip >= src.mip_levels || r.d.mip >= dst.mip_levels || r.s.layer + u64{r.s.count} > src.array_layers ||
            r.d.layer + u64{r.d.count} > dst.array_layers || r.so[2] || r.dof[2] || r.extent[2] != 1 ||
            r.so[0] < 0 || r.so[1] < 0 || r.dof[0] < 0 || r.dof[1] < 0 || !r.extent[0] || !r.extent[1]) return;
        const u32 sw = std::max(1u, src.width >> r.s.mip), sh = std::max(1u, src.height >> r.s.mip);
        const u32 dw = std::max(1u, dst.width >> r.d.mip), dh = std::max(1u, dst.height >> r.d.mip);
        if (u64{static_cast<u32>(r.so[0])} + r.extent[0] > sw || u64{static_cast<u32>(r.so[1])} + r.extent[1] > sh ||
            u64{static_cast<u32>(r.dof[0])} + r.extent[0] > dw || u64{static_cast<u32>(r.dof[1])} + r.extent[1] > dh) {
            return;
        }
        list.push_back(r);
    }
    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return;
    for (const auto& r : list) {
        const u32 sw = std::max(1u, src.width >> r.s.mip), sh = std::max(1u, src.height >> r.s.mip);
        const u32 dw = std::max(1u, dst.width >> r.d.mip), dh = std::max(1u, dst.height >> r.d.mip);
        const bool whole = !r.so[0] && !r.so[1] && !r.dof[0] && !r.dof[1] && r.extent[0] == sw &&
                           r.extent[1] == sh && sw == dw && sh == dh;
        for (u32 layer = 0; layer < r.s.count; ++layer) {
            bool ok;
            if (whole) {
                ok = m_backend->resolve_texture_2d(dst.texture.get(), r.d.mip, r.d.layer + layer, src.texture.get(),
                                                   r.s.mip, r.s.layer + layer, src.pixel_format);
            } else {
                // The resolve of the whole source level into a scratch, then
                // the region into the destination.
                ::vitreo::graphics::BackendTexture2DDesc desc{};
                desc.width = sw;
                desc.height = sh;
                desc.pixel_format = src.pixel_format;
                desc.render_target = true;
                auto scratch = m_backend->create_texture_2d(desc, nullptr, 0);
                ok = scratch &&
                     m_backend->resolve_texture_2d(scratch.get(), 0, 0, src.texture.get(), r.s.mip, r.s.layer + layer,
                                                   src.pixel_format) &&
                     m_backend->copy_texture_2d_region(dst.texture.get(), static_cast<unsigned>(r.dof[0]),
                                                       static_cast<unsigned>(r.dof[1]), scratch.get(),
                                                       static_cast<unsigned>(r.so[0]), static_cast<unsigned>(r.so[1]),
                                                       r.extent[0], r.extent[1], r.d.mip, r.d.layer + layer, 0, 0);
            }
            if (!ok) {
                warn_once("vkCmdResolveImage: backend refused the resolve");
                return;
            }
            state.recording->images.push_back({source->first, source_layout, source_layout, false, r.s.mip, r.s.layer + layer});
            state.recording->images.push_back(
                {destination->first, destination_layout, destination_layout, false, r.d.mip, r.d.layer + layer});
        }
    }
    state.recording_failed = false;
}

} // namespace vitreo::winapi::vulkan
