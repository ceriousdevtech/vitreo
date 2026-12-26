// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_media_bridge.cpp
/// @brief D3D11MediaBridge: MfD3D11Bridge on D3D11Manager's media members
///        (d3d11_media_textures.cpp).
#include "winapi/graphics/d3d11/d3d11_media_bridge.hpp"
#include "winapi/graphics/d3d11/d3d11.hpp"

namespace vitreo::winapi::inline d3d11 {

namespace {

D3D11Manager::MediaTextureDesc to_d3d11(const MfTextureDesc& d) {
    return D3D11Manager::MediaTextureDesc{d.width, d.height, d.mip_levels, d.array_size, d.format,
                                          d.usage, d.bind_flags, d.cpu_access_flags, d.misc_flags};
}

}  // namespace

GuestAddr D3D11MediaBridge::device_of(GuestAddr unknown) { return m_manager.media_device_of(unknown); }
GuestAddr D3D11MediaBridge::texture_of(GuestAddr unknown) { return m_manager.media_texture_of(unknown); }

bool D3D11MediaBridge::texture_desc(GuestAddr texture, MfTextureDesc& out) {
    D3D11Manager::MediaTextureDesc d{};
    if (!m_manager.media_texture_desc(texture, d)) return false;
    out = MfTextureDesc{d.width, d.height, d.mip_levels, d.array_size, d.format,
                        d.usage, d.bind_flags, d.cpu_access_flags, d.misc_flags};
    return true;
}

GuestAddr D3D11MediaBridge::texture_device(GuestAddr texture) { return m_manager.media_texture_device(texture); }

u32 D3D11MediaBridge::create_texture(GuestAddr device, const MfTextureDesc& desc, GuestAddr& out) {
    return m_manager.media_create_texture(device, to_d3d11(desc), out);
}

u32 D3D11MediaBridge::create_texture_over_surface(GuestAddr device, const MfTextureDesc& desc, void* native_surface,
                                                  std::shared_ptr<const void> keep_alive, GuestAddr& out) {
    return m_manager.media_create_texture_over_surface(device, to_d3d11(desc), native_surface, std::move(keep_alive),
                                                       out);
}

u32 D3D11MediaBridge::copy_surface_into(void* native_surface, std::shared_ptr<const void> keep_alive,
                                        GuestAddr texture) {
    return m_manager.media_copy_surface_into(native_surface, std::move(keep_alive), texture);
}

u32 D3D11MediaBridge::copy_surface_to_slice(void* native_surface, std::shared_ptr<const void> keep_alive,
                                            GuestAddr texture, u32 slice) {
    return m_manager.media_copy_surface_into(native_surface, std::move(keep_alive), texture, slice);
}

u32 D3D11MediaBridge::read_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch) {
    return m_manager.media_read_subresource(texture, sub, guest, pitch);
}

u32 D3D11MediaBridge::write_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch) {
    return m_manager.media_write_subresource(texture, sub, guest, pitch);
}

u32 D3D11MediaBridge::convert_video(GuestAddr device, const MfVideoConvert& c) {
    D3D11Manager::MediaVideoConvert v{};
    v.src_texture = c.src_texture;
    v.src_sub = c.src_sub;
    v.dst_texture = c.dst_texture;
    v.dst_sub = c.dst_sub;
    for (int i = 0; i < 4; ++i) {
        v.src_rect[i] = c.src_rect[i];
        v.dst_rect[i] = c.dst_rect[i];
    }
    v.rotation = c.rotation;
    v.mirror_h = c.mirror_h;
    v.mirror_v = c.mirror_v;
    v.border_argb = c.border_argb;
    v.src_matrix = c.src_matrix;
    v.dst_matrix = c.dst_matrix;
    v.src_full_range = c.src_full_range;
    v.dst_full_range = c.dst_full_range;
    v.src_siting = c.src_siting;
    v.dst_siting = c.dst_siting;
    return m_manager.media_convert_video(device, v);
}

u32 D3D11MediaBridge::set_surface_keep_alive(GuestAddr texture, std::shared_ptr<const void> keep_alive) {
    return m_manager.media_set_surface_keep_alive(texture, std::move(keep_alive));
}

u64 D3D11MediaBridge::texture_surface_id(GuestAddr texture) { return m_manager.media_texture_surface_id(texture); }

}  // namespace vitreo::winapi::d3d11
