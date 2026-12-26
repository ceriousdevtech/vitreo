// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d11_media_bridge.hpp
/// @brief MfD3D11Bridge (winapi/media/mfplat/mf_d3d11_bridge.hpp) on the
/// D3D11 owner: Media Foundation reaches D3D11 through this object only.
/// Staged: production installs it in MfPlatServices, and only the M4 objects,
/// which nothing creates while the gate is off, call it.

#pragma once

#include "winapi/media/mfplat/mf_d3d11_bridge.hpp"

namespace vitreo::winapi::inline d3d11 {

class D3D11Manager;

class D3D11MediaBridge final : public MfD3D11Bridge {
public:
    explicit D3D11MediaBridge(D3D11Manager& manager) : m_manager(manager) {}

    [[nodiscard]] GuestAddr device_of(GuestAddr unknown) override;
    [[nodiscard]] GuestAddr texture_of(GuestAddr unknown) override;
    [[nodiscard]] bool texture_desc(GuestAddr texture, MfTextureDesc& out) override;
    [[nodiscard]] GuestAddr texture_device(GuestAddr texture) override;
    [[nodiscard]] u32 create_texture(GuestAddr device, const MfTextureDesc& desc, GuestAddr& out) override;
    [[nodiscard]] u32 create_texture_over_surface(GuestAddr device, const MfTextureDesc& desc, void* native_surface,
                                                  std::shared_ptr<const void> keep_alive, GuestAddr& out) override;
    [[nodiscard]] u32 set_surface_keep_alive(GuestAddr texture, std::shared_ptr<const void> keep_alive) override;
    [[nodiscard]] u32 copy_surface_into(void* native_surface, std::shared_ptr<const void> keep_alive,
                                        GuestAddr texture) override;
    [[nodiscard]] u32 copy_surface_to_slice(void* native_surface, std::shared_ptr<const void> keep_alive,
                                            GuestAddr texture, u32 slice) override;
    [[nodiscard]] u32 read_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch) override;
    [[nodiscard]] u32 write_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch) override;
    [[nodiscard]] u32 convert_video(GuestAddr device, const MfVideoConvert& c) override;
    [[nodiscard]] u64 texture_surface_id(GuestAddr texture) override;

private:
    D3D11Manager& m_manager;
};

}  // namespace vitreo::winapi::d3d11
