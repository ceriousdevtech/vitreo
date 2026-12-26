// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d12_replay_copy.cpp
/// @brief Copies and resolves.
///        Split out of d3d12_replay.cpp as verbatim code motion.

#include "winapi/graphics/d3d12/d3d12_replay_internal.hpp"
#include "winapi/graphics/common/dxgi_format_traits.hpp"
#include "graphics/contracts/format_converter.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vitreo::winapi::inline d3d12 {

namespace {

[[nodiscard]] u32 plane_count_of(u32 format) {
    return format_plane_count(format);
}

/// Subresource index -> (mip, array slice, plane) (Learn, "Subresources":
/// MipSlice + ArraySlice * MipLevels + PlaneSlice * MipLevels * ArraySize).
void split_subresource(const Resource& r, u32 index, u32& mip, u32& slice,
                       u32& plane) {
    const u32 mips = std::max(1u, r.desc.mip_levels);
    const u32 slices = std::max(1u, r.array_size());
    mip = index % mips;
    slice = (index / mips) % slices;
    plane = index / (mips * slices);
}

/// One plane of @p texture. Plane 0 of NV12 / P010 / P016 is luma_plane():
/// the parent's region copy writes chroma as well (Learn DXGI_FORMAT: Y and
/// UV are separate subresources). Plane 1 is the half-size chroma texture.
/// A non-planar plane 0 is the texture itself. Null when @p plane is not a
/// plane this texture can address alone.
[[nodiscard]] ::vitreo::graphics::BackendTexture2D* plane_image(
    ::vitreo::graphics::BackendTexture2D* texture, u32 plane) {
    if (texture == nullptr) return nullptr;
    const bool planar =
        ::vitreo::graphics::is_planar_format(texture->desc().pixel_format);
    if (plane == 0) {
        if (!planar) return texture;
        ::vitreo::graphics::BackendTexture2D* luma = texture->luma_plane();
        return luma != nullptr && luma != texture ? luma : nullptr;
    }
    if (plane != 1 || !planar) return nullptr;
    ::vitreo::graphics::BackendTexture2D* chroma = texture->view_plane(
        ::vitreo::graphics::planar_chroma_format(texture->desc().pixel_format));
    return chroma != nullptr && chroma != texture ? chroma : nullptr;
}

/// One plane of a combined depth-stencil texture, whole texels, both
/// directions. Learn (CopyTextureRegion): depth and stencil are separate
/// subresources. The backend stores them as a float depth plane and a byte
/// stencil plane (readback_ / update_depth_stencil_plane) and can move
/// either for a single-sample Depth32Float_Stencil8 texture.
[[nodiscard]] bool copy_depth_stencil_subresource(
    ::vitreo::graphics::GraphicsBackendDevice& backend, ::vitreo::graphics::BackendTexture2D& dst,
    u32 dst_mip, u32 dst_slice, ::vitreo::graphics::BackendTexture2D& src, u32 src_mip,
    u32 src_slice, bool stencil, u32 dst_x, u32 dst_y, u32 src_x, u32 src_y,
    u32 width, u32 height) {
    const auto& sd = src.desc();
    const auto& dd = dst.desc();
    if (sd.pixel_format != dd.pixel_format || sd.sample_count != dd.sample_count ||
        sd.sample_count > 1) {
        return false;
    }
    const u32 texel = stencil ? 1u : 4u;
    const u32 sw = std::max(1u, sd.width >> src_mip);
    const u32 sh = std::max(1u, sd.height >> src_mip);
    const u32 dw = std::max(1u, dd.width >> dst_mip);
    const u32 dh = std::max(1u, dd.height >> dst_mip);
    if (width == 0 || height == 0 || src_x >= sw || src_y >= sh ||
        dst_x >= dw || dst_y >= dh) {
        return true;
    }
    width = std::min(width, std::min(sw - src_x, dw - dst_x));
    height = std::min(height, std::min(sh - src_y, dh - dst_y));
    g_replay_cpu_waits.fetch_add(1, std::memory_order_relaxed);
    ::vitreo::graphics::frame_profile::WaitScope profile_wait("replay:texture-region-cpu-copy");
    if (auto completion = replay_flush_completion(backend)) {
        (void)completion->wait();
    } else {
        (void)replay_wait_idle(backend);
    }
    std::vector<u8> src_level(static_cast<usize>(sw) * sh * texel);
    const unsigned src_pitch = sw * texel;
    if (!src.readback_depth_stencil_plane(src_mip, src_slice, stencil,
                                          src_level.data(), src_pitch)) {
        return false;
    }
    const bool same = &src == &dst && src_mip == dst_mip && src_slice == dst_slice;
    if (same) {
        std::vector<u8> box(static_cast<usize>(width) * height * texel);
        for (u32 row = 0; row < height; ++row) {
            std::memcpy(box.data() + static_cast<usize>(row) * width * texel,
                        src_level.data() +
                            (static_cast<usize>(src_y + row) * sw + src_x) * texel,
                        static_cast<usize>(width) * texel);
        }
        for (u32 row = 0; row < height; ++row) {
            std::memcpy(src_level.data() +
                            (static_cast<usize>(dst_y + row) * sw + dst_x) * texel,
                        box.data() + static_cast<usize>(row) * width * texel,
                        static_cast<usize>(width) * texel);
        }
        return dst.update_depth_stencil_plane(dst_mip, dst_slice, stencil,
                                              src_level.data(), src_pitch);
    }
    const bool covers = dst_x == 0 && dst_y == 0 && width == dw && height == dh;
    std::vector<u8> dst_level(static_cast<usize>(dw) * dh * texel);
    const unsigned dst_pitch = dw * texel;
    if (!covers &&
        !dst.readback_depth_stencil_plane(dst_mip, dst_slice, stencil,
                                          dst_level.data(), dst_pitch)) {
        return false;
    }
    for (u32 row = 0; row < height; ++row) {
        std::memcpy(dst_level.data() +
                        (static_cast<usize>(dst_y + row) * dw + dst_x) * texel,
                    src_level.data() +
                        (static_cast<usize>(src_y + row) * sw + src_x) * texel,
                    static_cast<usize>(width) * texel);
    }
    return dst.update_depth_stencil_plane(dst_mip, dst_slice, stencil,
                                          dst_level.data(), dst_pitch);
}

}  // namespace

void Replayer::copy_volume_footprint(const cmd::CopyTextureRegion& c,
                                     Resource& buffer, Resource& texture,
                                     bool to_buffer) {
    const CopyLocation& footprint = to_buffer ? c.dst : c.src;
    const CopyLocation& location = to_buffer ? c.src : c.dst;
    // Learn (Subresources): a Texture3D index is the mip. ArraySize is 1,
    // so the index is not "mip + slice * mips" the way a 2D array is.
    const u32 mip = location.subresource;
    const FormatBlock block = format_block_info(footprint.format);
    const u32 bw = std::max(1u, block.width);
    const u32 bh = std::max(1u, block.height);
    // Footprint rows are rows of blocks; its slices are Height/bh rows.
    const u64 slice_pitch =
        static_cast<u64>(footprint.row_pitch) * ((footprint.height + bh - 1) / bh);
    u32 x = 0, y = 0, z = 0;
    u32 width = footprint.width, height = footprint.height, depth = footprint.depth;
    u64 offset = buffer.offset + footprint.offset;
    if (to_buffer) {
        if (c.has_box) {
            x = c.box[0];
            y = c.box[1];
            z = c.box[2];
            width = c.box[3] - c.box[0];
            height = c.box[4] - c.box[1];
            depth = c.box[5] - c.box[2];
        }
        offset += static_cast<u64>(c.z) * slice_pitch +
                  static_cast<u64>(c.y / bh) * footprint.row_pitch +
                  static_cast<u64>(c.x / bw) * block.bytes;
    } else {
        x = c.x;
        y = c.y;
        z = c.z;
        if (c.has_box) {
            offset += static_cast<u64>(c.box[2]) * slice_pitch +
                      static_cast<u64>(c.box[1] / bh) * footprint.row_pitch +
                      static_cast<u64>(c.box[0] / bw) * block.bytes;
            width = c.box[3] - c.box[0];
            height = c.box[4] - c.box[1];
            depth = c.box[5] - c.box[2];
        }
    }
    if (width == 0 || height == 0 || depth == 0) return;
    if (!f.m_backend.copy_texture_3d_buffer_region(
            texture.texture3d.get(), mip, x, y, z, width, height, depth,
            buffer.buffer(), offset, footprint.row_pitch, slice_pitch,
            /*to_texture=*/!to_buffer)) {
        unimplemented("CopyTextureRegion",
                      "a Texture3D footprint copy the backend refused");
    }
}

void Replayer::copy_depth_stencil_plane(const cmd::CopyTextureRegion& c,
                                        Resource& buffer, Resource& texture,
                                        u32 mip, u32 slice, u32 plane,
                                        bool to_buffer) {
    // D3D12 addresses a depth-stencil format's planes apart: plane 0 is the
    // depth (R32_TYPELESS footprints: a D24 value in bits 0-23, a D32 float
    // as is), plane 1 the stencil (R8_TYPELESS) (d3d12_layout.cpp). The
    // backend keeps them as a float depth and a byte stencil, which it reads
    // and writes whole (readback_ / update_depth_stencil_plane), so the
    // bytes are converted on the CPU once the GPU has finished with the
    // texture -- a wait here -- and written back in order.
    const CopyLocation& footprint = to_buffer ? c.dst : c.src;
    const bool stencil = plane == 1;
    const bool d24 = dxgi_d24_family(texture.desc.format);
    const u32 level_w = static_cast<u32>(std::max<u64>(1, texture.desc.width >> mip));
    const u32 level_h = std::max(1u, texture.desc.height >> mip);
    const u32 texel = stencil ? 1u : 4u;
    std::vector<u8> level(static_cast<usize>(level_w) * level_h * texel);
    const unsigned level_pitch = level_w * texel;
    g_replay_cpu_waits.fetch_add(1, std::memory_order_relaxed);
    ::vitreo::graphics::frame_profile::WaitScope profile_wait("replay:depth-stencil-plane-copy");
    if (auto completion = replay_flush_completion(f.m_backend)) {
        (void)completion->wait();
    } else {
        (void)replay_wait_idle(f.m_backend);
    }
    if (!texture.texture->readback_depth_stencil_plane(mip, slice, stencil,
                                                       level.data(), level_pitch)) {
        unimplemented("CopyTextureRegion", "a depth-stencil plane the backend "
                                           "cannot read");
        return;
    }
    // The box within the level, and where it lands in the footprint.
    u32 x = 0, y = 0, width = footprint.width, height = footprint.height;
    u32 fx = 0, fy = 0;
    if (to_buffer) {
        if (c.has_box) {
            x = c.box[0];
            y = c.box[1];
            width = c.box[3] - c.box[0];
            height = c.box[4] - c.box[1];
        }
        fx = c.x;
        fy = c.y;
    } else {
        x = c.x;
        y = c.y;
        if (c.has_box) {
            fx = c.box[0];
            fy = c.box[1];
            width = c.box[3] - c.box[0];
            height = c.box[4] - c.box[1];
        }
    }
    if (width == 0 || height == 0 || x >= level_w || y >= level_h) return;
    width = std::min(width, level_w - x);
    height = std::min(height, level_h - y);
    const u64 row_pitch = footprint.row_pitch;
    const u64 base = footprint.offset + static_cast<u64>(fy) * row_pitch +
                     static_cast<u64>(fx) * texel;
    const usize span = static_cast<usize>((height - 1) * row_pitch + width * texel);
    std::vector<u8> rows(span);
    if (to_buffer) {
        for (u32 r = 0; r < height; ++r) {
            for (u32 col = 0; col < width; ++col) {
                const u8* from = level.data() +
                                 (static_cast<usize>(y + r) * level_w + x + col) * texel;
                u8* to = rows.data() + r * row_pitch + col * texel;
                if (stencil) {
                    *to = *from;
                    continue;
                }
                float depth = 0.0f;
                std::memcpy(&depth, from, 4);
                u32 stored = 0;
                if (d24) {
                    // UNORM24 from a float32 product, rounded to nearest even
                    // (measured, a05 clear "D24S8 clear 0.3": 004ccccc).
                    const float scaled =
                        std::clamp(depth, 0.0f, 1.0f) * 16777215.0f;
                    stored = static_cast<u32>(std::nearbyint(scaled));
                } else {
                    std::memcpy(&stored, &depth, 4);
                }
                std::memcpy(to, &stored, 4);
            }
        }
        ::vitreo::graphics::BackendBuffer* staging = nullptr;
        u64 staging_offset = 0;
        u8* host = nullptr;
        std::unique_ptr<::vitreo::graphics::BackendBuffer> large;
        if (span <= CONSTANT_CHUNK_BYTES / 4 &&
            reserve(span, staging, staging_offset, host)) {
            std::memcpy(host, rows.data(), span);
        } else {
            ::vitreo::graphics::BackendBufferDesc desc{};
            desc.byte_width = static_cast<unsigned>(span);
            large = f.m_backend.create_buffer(desc, rows.data());
            staging = large.get();
            staging_offset = 0;
        }
        if (staging == nullptr ||
            !f.m_backend.copy_buffer_region(buffer.buffer(), buffer.offset + base,
                                            staging, staging_offset, span)) {
            d3d12_dropped("CopyTextureRegion: the plane copy was refused");
        }
        return;
    }
    // Buffer -> plane: the footprint's bytes into the level, written back.
    if (!gpu_read(buffer, base, rows.data(), span)) return;
    for (u32 r = 0; r < height; ++r) {
        for (u32 col = 0; col < width; ++col) {
            const u8* from = rows.data() + r * row_pitch + col * texel;
            u8* to = level.data() +
                     (static_cast<usize>(y + r) * level_w + x + col) * texel;
            if (stencil) {
                *to = *from;
                continue;
            }
            u32 stored = 0;
            std::memcpy(&stored, from, 4);
            float depth = 0.0f;
            if (d24) {
                depth = static_cast<float>(stored & 0xFFFFFFu) / 16777215.0f;
            } else {
                std::memcpy(&depth, &stored, 4);
            }
            std::memcpy(to, &depth, 4);
        }
    }
    if (!texture.texture->update_depth_stencil_plane(mip, slice, stencil,
                                                     level.data(), level_pitch)) {
        unimplemented("CopyTextureRegion", "a depth-stencil plane the backend "
                                           "cannot write");
    }
}

void Replayer::resolve(Resource& dst, Resource& src,
                       const cmd::ResolveSubresource& c) {
    u32 dmip = 0, dslice = 0, dplane = 0;
    u32 smip = 0, sslice = 0, splane = 0;
    split_subresource(dst, c.dst_sub, dmip, dslice, dplane);
    split_subresource(src, c.src_sub, smip, sslice, splane);
    if (dst.texture == nullptr || src.texture == nullptr) return;
    // MIN / MAX / DECOMPRESS never reach here (the command list refuses
    // them). What remains is AVERAGE, including a depth plane.
    ::vitreo::graphics::PixelFormat format = ::vitreo::graphics::pixel_format_from_dxgi(c.format);
    if (format == ::vitreo::graphics::PixelFormat::Unknown &&
        src.texture->desc().pixel_format == dst.texture->desc().pixel_format &&
        (c.format == 0 || c.format == src.desc.format ||
         c.format == dst.desc.format)) {
        // DXGI_FORMAT_UNKNOWN, or a resource format whose only storage is
        // the texture's own (texture_storage_format, e.g. XR_BIAS as R32).
        format = src.texture->desc().pixel_format;
    }
    const u32 sw = std::max(1u, src.texture->desc().width >> smip);
    const u32 sh = std::max(1u, src.texture->desc().height >> smip);
    // Learn (ResolveSubresource, D3D12_RESOLVE_MODE_AVERAGE): the call with
    // no mode averages every sample. AVERAGE includes the depth plane. A
    // stencil subresource is the other plane (Learn, CopyTextureRegion:
    // depth and stencil are separate subresources) and is the same average
    // of the values stored there. A rectangle that is not the whole
    // subresource at (0, 0) stays refused: the resolve draws the full plane.
    const bool stored_depth =
        ::vitreo::graphics::format_table(src.texture->desc().pixel_format).is_depth &&
        ::vitreo::graphics::format_table(dst.texture->desc().pixel_format).is_depth;
    const bool asked_depth = ::vitreo::graphics::format_table(format).is_depth;
    if (stored_depth || asked_depth) {
        const bool entire =
            !c.has_rect || (c.rect[0] == 0 && c.rect[1] == 0 &&
                            c.rect[2] == static_cast<i32>(sw) &&
                            c.rect[3] == static_cast<i32>(sh));
        const bool stencil = dplane == 1 || splane == 1;
        if (!entire || c.dst_x != 0 || c.dst_y != 0 || dplane != splane ||
            dplane > 1) {
            unimplemented("ResolveSubresourceRegion",
                          "a scratch resolve the backend refused");
            return;
        }
        if (!f.m_backend.resolve_depth_stencil_2d(
                dst.texture.get(), dmip, dslice, src.texture.get(), smip,
                sslice, stencil)) {
            unimplemented("ResolveSubresource",
                          stencil ? "a stencil resolve" : "a depth resolve");
        }
        return;
    }
    if (!c.has_rect && c.dst_x == 0 && c.dst_y == 0) {
        if (format == ::vitreo::graphics::PixelFormat::Unknown) {
            unimplemented("ResolveSubresource", "an unmapped resolve format");
            return;
        }
        (void)f.m_backend.resolve_texture_2d(
            dst.texture.get(), dmip, dslice, src.texture.get(), smip, sslice,
            format);
        return;
    }
    if (dplane != 0 || splane != 0 || format == ::vitreo::graphics::PixelFormat::Unknown) {
        unimplemented("ResolveSubresourceRegion",
                      "a scratch resolve the backend refused");
        return;
    }
    // ResolveSubresourceRegion: the source averaged whole into a target the
    // same size, then the rectangle copied to (DstX, DstY). A rectangle
    // that is the whole subresource at (0, 0) resolves straight into the
    // destination the caller created.
    i32 left = 0, top = 0, right = static_cast<i32>(sw), bottom = static_cast<i32>(sh);
    if (c.has_rect) {
        left = c.rect[0];
        top = c.rect[1];
        right = c.rect[2];
        bottom = c.rect[3];
    }
    if (left < 0 || top < 0 || right <= left || bottom <= top ||
        right > static_cast<i32>(sw) || bottom > static_cast<i32>(sh)) {
        return;
    }
    const u32 dw = std::max(1u, dst.texture->desc().width >> dmip);
    const u32 dh = std::max(1u, dst.texture->desc().height >> dmip);
    const bool entire = left == 0 && top == 0 && right == static_cast<i32>(sw) &&
                        bottom == static_cast<i32>(sh);
    if (entire && c.dst_x == 0 && c.dst_y == 0 && dw == sw && dh == sh) {
        if (!f.m_backend.resolve_texture_2d(dst.texture.get(), dmip, dslice,
                                            src.texture.get(), smip, sslice,
                                            format)) {
            unimplemented("ResolveSubresourceRegion",
                          "a scratch resolve the backend refused");
        }
        return;
    }
    ::vitreo::graphics::BackendTexture2DDesc desc{};
    desc.width = sw;
    desc.height = sh;
    desc.mip_levels = 1;
    desc.array_size = 1;
    desc.sample_count = 1;
    desc.pixel_format = format;
    desc.render_target = true;
    auto scratch = f.m_backend.create_texture_2d(desc, nullptr, 0);
    if (!scratch ||
        !f.m_backend.resolve_texture_2d(scratch.get(), 0, 0, src.texture.get(),
                                        smip, sslice, format)) {
        unimplemented("ResolveSubresourceRegion", "a scratch resolve the "
                                                  "backend refused");
        return;
    }
    ::vitreo::graphics::BackendTextureLocation to{};
    to.texture_2d = dst.texture.get();
    to.mip = dmip;
    to.slice = dslice;
    to.x = c.dst_x;
    to.y = c.dst_y;
    ::vitreo::graphics::BackendTextureLocation from{};
    from.texture_2d = scratch.get();
    from.x = static_cast<unsigned>(left);
    from.y = static_cast<unsigned>(top);
    if (!f.m_backend.copy_texture_elements(to, from,
                                           static_cast<unsigned>(right - left),
                                           static_cast<unsigned>(bottom - top), 1)) {
        d3d12_dropped("ResolveSubresourceRegion: the backend refused the copy");
    }
    // Kept until the GPU has run the copy.
    rr.scratch_textures.push_back(
        {std::move(scratch), generation()});
}

void Replayer::copy_texture_region(const cmd::CopyTextureRegion& c) {
    Resource* dst = resource(c.dst.resource, c.dst.serial);
    Resource* src = resource(c.src.resource, c.src.serial);
    if (dst == nullptr || src == nullptr) return;
    const bool dst_buffer =
        c.dst.type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    const bool src_buffer =
        c.src.type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    if (dst_buffer == src_buffer) {
        if (dst_buffer) return;  // footprint to footprint is invalid
        // Learn (CopyTextureRegion, D3D12_BOX): a volume copy is one mip
        // and a texel box. right/bottom/back are exclusive. A null box is
        // the whole mip, including its depth -- not one W slice.
        if (dst->texture3d && src->texture3d) {
            const u32 dmips = std::max(1u, dst->desc.mip_levels);
            const u32 smips = std::max(1u, src->desc.mip_levels);
            if (c.dst.subresource >= dmips || c.src.subresource >= smips) {
                d3d12_dropped("CopyTextureRegion: backend refused the copy");
                return;
            }
            ::vitreo::graphics::BackendTextureLocation to{};
            ::vitreo::graphics::BackendTextureLocation from{};
            to.texture_3d = dst->texture3d.get();
            to.mip = c.dst.subresource;
            to.x = c.x;
            to.y = c.y;
            to.z = c.z;
            from.texture_3d = src->texture3d.get();
            from.mip = c.src.subresource;
            u32 width = 0;
            u32 height = 0;
            u32 depth = 0;
            if (c.has_box) {
                from.x = c.box[0];
                from.y = c.box[1];
                from.z = c.box[2];
                width = c.box[3] - c.box[0];
                height = c.box[4] - c.box[1];
                depth = c.box[5] - c.box[2];
            } else {
                const u32 mip = from.mip;
                width = std::max(1u, static_cast<u32>(src->desc.width) >> mip);
                height = std::max(1u, src->desc.height >> mip);
                depth = std::max(1u, src->desc.depth_or_array_size >> mip);
            }
            if (width == 0 || height == 0 || depth == 0) return;
            if (!f.m_backend.copy_texture_elements(to, from, width, height,
                                                   depth)) {
                d3d12_dropped("CopyTextureRegion: backend refused the copy");
            }
            return;
        }
        // Texture to texture.
        u32 dmip = 0, dslice = 0, dplane = 0, smip = 0, sslice = 0, splane = 0;
        split_subresource(*dst, c.dst.subresource, dmip, dslice, dplane);
        split_subresource(*src, c.src.subresource, smip, sslice, splane);
        const bool dst_ds = dst->texture != nullptr &&
                            plane_count_of(dst->desc.format) == 2 &&
                            dxgi_packed_depth_stencil(dst->desc.format);
        const bool src_ds = src->texture != nullptr &&
                            plane_count_of(src->desc.format) == 2 &&
                            dxgi_packed_depth_stencil(src->desc.format);
        // Learn (CopyTextureRegion): a depth-stencil buffer's depth and
        // stencil planes are separate subresources. Copy each plane the
        // backend can read and write; a combined blit would overwrite the
        // other plane.
        if (dst_ds && src_ds && dplane == splane && dplane <= 1) {
            u32 sx = 0, sy = 0, width = 0, height = 0;
            if (c.has_box) {
                sx = c.box[0];
                sy = c.box[1];
                width = c.box[3] - c.box[0];
                height = c.box[4] - c.box[1];
            } else {
                width = std::max(1u, src->texture->desc().width >> smip);
                height = std::max(1u, src->texture->desc().height >> smip);
            }
            if (!copy_depth_stencil_subresource(
                    f.m_backend, *dst->texture, dmip, dslice, *src->texture,
                    smip, sslice, dplane == 1, c.x, c.y, sx, sy, width,
                    height)) {
                unimplemented("CopyTextureRegion",
                              dplane == 1 ? "stencil-plane copies"
                                          : "a depth-stencil plane the backend "
                                            "cannot read");
            }
            return;
        }
        if (dplane == 1 && splane == 1 && dst->texture && src->texture) {
            ::vitreo::graphics::BackendTexture2D* to_plane = plane_image(dst->texture.get(), 1);
            ::vitreo::graphics::BackendTexture2D* from_plane =
                plane_image(src->texture.get(), 1);
            if (to_plane == nullptr || from_plane == nullptr) {
                unimplemented("CopyTextureRegion", "stencil-plane copies");
                return;
            }
            ::vitreo::graphics::BackendTextureLocation to{};
            ::vitreo::graphics::BackendTextureLocation from{};
            to.texture_2d = to_plane;
            to.mip = dmip;
            to.slice = dslice;
            to.x = c.x;
            to.y = c.y;
            from.texture_2d = from_plane;
            from.mip = smip;
            from.slice = sslice;
            u32 width = 0, height = 0;
            if (c.has_box) {
                from.x = c.box[0];
                from.y = c.box[1];
                width = c.box[3] - c.box[0];
                height = c.box[4] - c.box[1];
            } else {
                width = std::max(1u, from_plane->desc().width >> smip);
                height = std::max(1u, from_plane->desc().height >> smip);
            }
            if (width == 0 || height == 0) return;
            if (!f.m_backend.copy_texture_elements(to, from, width, height, 1)) {
                unimplemented("CopyTextureRegion", "stencil-plane copies");
            }
            return;
        }
        if (dplane != 0 || splane != 0) {
            unimplemented("CopyTextureRegion", "stencil-plane copies");
            return;
        }
        ::vitreo::graphics::BackendTextureLocation to{};
        ::vitreo::graphics::BackendTextureLocation from{};
        // Plane 0 of NV12 / P010 / P016 is the luma texture. The parent
        // would take a planar region copy, which writes chroma as well.
        ::vitreo::graphics::BackendTexture2D* dst_image = dst->texture.get();
        ::vitreo::graphics::BackendTexture2D* src_image = src->texture.get();
        const auto wants_luma = [](const Resource& resource,
                                   ::vitreo::graphics::BackendTexture2D* image) {
            return image != nullptr && plane_count_of(resource.desc.format) > 1 &&
                   ::vitreo::graphics::is_planar_format(image->desc().pixel_format);
        };
        const bool dst_luma = wants_luma(*dst, dst_image);
        const bool src_luma = wants_luma(*src, src_image);
        if (dst_luma) dst_image = plane_image(dst_image, 0);
        if (src_luma) src_image = plane_image(src_image, 0);
        if ((dst_luma && dst_image == nullptr) ||
            (src_luma && src_image == nullptr)) {
            unimplemented("CopyTextureRegion", "a planar luma plane");
            return;
        }
        to.texture_2d = dst_image;
        to.texture_3d = dst->texture3d.get();
        to.mip = dmip;
        to.slice = dslice;
        to.x = c.x;
        to.y = c.y;
        to.z = c.z;
        from.texture_2d = src_image;
        from.texture_3d = src->texture3d.get();
        from.mip = smip;
        from.slice = sslice;
        u32 width = 0, height = 0, depth = 1;
        if (c.has_box) {
            from.x = c.box[0];
            from.y = c.box[1];
            from.z = c.box[2];
            width = c.box[3] - c.box[0];
            height = c.box[4] - c.box[1];
            depth = c.box[5] - c.box[2];
        } else {
            const u32 w = static_cast<u32>(src->desc.width);
            width = std::max(1u, w >> smip);
            height = std::max(1u, src->desc.height >> smip);
            depth = src->texture3d ? std::max(1u, src->desc.depth_or_array_size >>
                                                      smip)
                                   : 1u;
        }
        if (width == 0 || height == 0 || depth == 0) return;
        if (!f.m_backend.copy_texture_elements(to, from, width, height, depth)) {
            d3d12_dropped("CopyTextureRegion: backend refused the copy");
        }
        return;
    }
    // Buffer <-> texture through a placed footprint.
    const CopyLocation& footprint = dst_buffer ? c.dst : c.src;
    Resource* buffer_resource = dst_buffer ? dst : src;
    Resource* texture_resource = dst_buffer ? src : dst;
    const CopyLocation& texture_location = dst_buffer ? c.src : c.dst;
    if (!buffer_resource->is_buffer()) return;
    if (texture_resource->texture3d) {
        copy_volume_footprint(c, *buffer_resource, *texture_resource, dst_buffer);
        return;
    }
    if (!texture_resource->texture) return;
    u32 mip = 0, slice = 0, plane = 0;
    split_subresource(*texture_resource, texture_location.subresource, mip,
                      slice, plane);
    if (plane_count_of(texture_resource->desc.format) == 2 &&
        dxgi_packed_depth_stencil(texture_resource->desc.format)) {
        copy_depth_stencil_plane(c, *buffer_resource, *texture_resource, mip,
                                 slice, plane, dst_buffer);
        return;
    }
    ::vitreo::graphics::BackendTexture2D* image = texture_resource->texture.get();
    const bool planar_planes =
        plane_count_of(texture_resource->desc.format) > 1 &&
        ::vitreo::graphics::is_planar_format(image->desc().pixel_format);
    if (planar_planes || plane != 0) {
        // Plane 0 is the luma texture; plane 1 is the half-size chroma
        // texture. The footprint is already in that plane's texels
        // (R8 / R16, or R8G8 / R16G16).
        image = plane_image(image, plane);
        if (image == nullptr) {
            unimplemented("CopyTextureRegion",
                          plane == 0 ? "a planar luma plane"
                                     : "plane footprint copies of this format");
            return;
        }
    }
    // The texel rectangle: the box (source texture) or the footprint's size.
    u32 x = 0, y = 0, width = footprint.width, height = footprint.height;
    u64 offset = buffer_resource->offset + footprint.offset;
    const FormatBlock block = format_block_info(footprint.format);
    if (dst_buffer) {
        if (c.has_box) {
            x = c.box[0];
            y = c.box[1];
            width = c.box[3] - c.box[0];
            height = c.box[4] - c.box[1];
        }
        // The destination footprint is written at (DstX, DstY) within it.
        offset += static_cast<u64>(c.y / std::max(1u, block.height)) *
                      footprint.row_pitch +
                  static_cast<u64>(c.x / std::max(1u, block.width)) *
                      block.bytes;
    } else {
        x = c.x;
        y = c.y;
        if (c.has_box) {
            offset += static_cast<u64>(c.box[1] / std::max(1u, block.height)) *
                          footprint.row_pitch +
                      static_cast<u64>(c.box[0] / std::max(1u, block.width)) *
                          block.bytes;
            width = c.box[3] - c.box[0];
            height = c.box[4] - c.box[1];
        }
    }
    if (width == 0 || height == 0) return;
    if (!f.m_backend.copy_texture_buffer_region(
            image, mip, slice, x, y, width, height, buffer_resource->buffer(),
            offset, footprint.row_pitch, /*to_texture=*/!dst_buffer)) {
        d3d12_dropped("CopyTextureRegion: backend refused the footprint copy");
    }
}

void Replayer::copy_resource(const cmd::CopyResource& c) {
    Resource* dst = resource(c.dst, c.dst_serial);
    Resource* src = resource(c.src, c.src_serial);
    if (dst == nullptr || src == nullptr) return;
    if (dst->feedback_map && src->feedback_map) {
        // Same geometry (the command list checked): the opaque storage.
        if (!f.m_backend.copy_buffer_region(dst->buffer(), dst->offset,
                                            src->buffer(), src->offset,
                                            dst->feedback.total_words() * 4u)) {
            d3d12_dropped("CopyResource: backend refused the feedback map copy");
        }
        return;
    }
    if (dst->is_buffer()) {
        if (!f.m_backend.copy_buffer_region(dst->buffer(), dst->offset,
                                            src->buffer(), src->offset,
                                            dst->desc.width)) {
            d3d12_dropped("CopyResource: backend refused the buffer copy");
        }
        return;
    }
    if (dst->texture3d && src->texture3d) {
        (void)f.m_backend.copy_texture_3d(dst->texture3d.get(),
                                          src->texture3d.get());
        return;
    }
    if (dst->texture && src->texture) {
        (void)f.m_backend.copy_texture_2d(dst->texture.get(), src->texture.get());
    }
}

}  // namespace vitreo::winapi::d3d12
