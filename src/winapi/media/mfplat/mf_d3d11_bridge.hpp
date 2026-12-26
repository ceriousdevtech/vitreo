// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_d3d11_bridge.hpp
/// @brief What Media Foundation (the DXGI device manager, DXGI buffers, the
/// video sample allocator and the decoders' D3D11 mode) needs from the D3D11
/// owner, declared here so winapi/media never includes a
/// winapi/graphics/d3d11 header. The D3D11 side implements it
/// (winapi/graphics/d3d11/d3d11_media_bridge.hpp) on D3D11Manager's media
/// members; ctest replaces it with a fake.
///
/// Guest-visible COM calls on D3D11 objects (QueryInterface, AddRef,
/// Release, private data) are not here: MF makes them through
/// MfRuntime::call like on any guest interface. This interface holds only
/// what COM cannot express: recognising Vitreo's own objects, textures over
/// a host decoder's surface, and the contiguous-layout transfers of
/// IMFDXGIBuffer::Lock / Unlock.

#pragma once

#include <vitreo/common.hpp>

#include <memory>

namespace vitreo::winapi::inline mfplat {

/// D3D11_TEXTURE2D_DESC without SampleDesc (MF's textures are always
/// SampleDesc 1/0). Field order and meaning as d3d11.h.
struct MfTextureDesc {
    u32 width{0}, height{0}, mip_levels{1}, array_size{1}, format{0};
    u32 usage{0}, bind_flags{0}, cpu_access_flags{0}, misc_flags{0};
    bool operator==(const MfTextureDesc&) const = default;
};

/// One video picture converted on the GPU (the Video Processor MFT's D3D11
/// mode; graphics/contracts/backend_video_convert.hpp has the conversion
/// rules). Rectangles are left, top, right, bottom in picture pixels of the
/// subresource's level; rotation is clockwise degrees applied to the source
/// rectangle, the mirrors after it; matrices are 0 BT.601, 1 BT.709, 2
/// BT.2020, 3 SMPTE 240M; sitings are MFVideoChromaSubsampling flags (0 =
/// MPEG-2).
struct MfVideoConvert {
    GuestAddr src_texture{0};
    u32 src_sub{0};
    i32 src_rect[4]{};
    GuestAddr dst_texture{0};
    u32 dst_sub{0};
    i32 dst_rect[4]{};
    u32 rotation{0};
    bool mirror_h{false}, mirror_v{false};
    u32 border_argb{0xFF000000u};
    u8 src_matrix{0}, dst_matrix{0};
    bool src_full_range{false}, dst_full_range{false};
    u32 src_siting{0}, dst_siting{0};
};

class MfD3D11Bridge {
public:
    virtual ~MfD3D11Bridge() = default;
    /// The ID3D11Device* of the Vitreo device @p unknown is a device-level
    /// interface of (ID3D11Device, IDXGIDevice, ID3D11Multithread, the D3D10
    /// facet), 0 otherwise. No reference is taken.
    [[nodiscard]] virtual GuestAddr device_of(GuestAddr unknown) = 0;
    /// The ID3D11Texture2D* of the Vitreo 2D texture @p unknown is an
    /// interface of (the texture or its IDXGIResource / IDXGISurface /
    /// IDXGIKeyedMutex facets), 0 otherwise (not a texture, a 1D or 3D
    /// texture, a buffer). No reference is taken.
    [[nodiscard]] virtual GuestAddr texture_of(GuestAddr unknown) = 0;
    /// The description ID3D11Texture2D::GetDesc reports for @p texture.
    [[nodiscard]] virtual bool texture_desc(GuestAddr texture, MfTextureDesc& out) = 0;
    /// The ID3D11Device* that created @p texture (no reference), 0 if none.
    [[nodiscard]] virtual GuestAddr texture_device(GuestAddr texture) = 0;
    /// A new texture of @p desc on @p device (ID3D11Device::CreateTexture2D's
    /// descriptor rules, plus D3D11_BIND_DECODER, which with the gate off only this
    /// path may carry). @p out receives the one reference. HRESULT.
    [[nodiscard]] virtual u32 create_texture(GuestAddr device, const MfTextureDesc& desc, GuestAddr& out) = 0;
    /// The zero-copy form: @p desc (NV12 / P010, DEFAULT, binds within
    /// DECODER | SHADER_RESOURCE, no misc flags) whose planes are those of
    /// @p native_surface, kept with @p keep_alive until the texture's last
    /// release. E_FAIL when the backend cannot alias the surface (the caller
    /// then copies), E_INVALIDARG for a description the zero-copy form never
    /// carries.
    [[nodiscard]] virtual u32 create_texture_over_surface(GuestAddr device, const MfTextureDesc& desc,
                                                          void* native_surface, std::shared_ptr<const void> keep_alive,
                                                          GuestAddr& out) = 0;
    /// A texture made by create_texture_over_surface, kept by a decoder over
    /// a recycled host surface (winoracle-gpu's HEVC output pool):
    /// @p keep_alive (null: none) replaces what keeps the surface's owner;
    /// the previous owner is released only after the work queued so far has
    /// executed. The texture's own reference on the surface stays, so the
    /// surface (and its id) outlives the owner. E_INVALIDARG for a texture
    /// that is not over a surface.
    [[nodiscard]] virtual u32 set_surface_keep_alive(GuestAddr texture, std::shared_ptr<const void> keep_alive) = 0;
    /// GPU copy of @p native_surface's planes (at @p texture's size) into
    /// subresource 0 of @p texture, on the immediate context's timeline; no
    /// CPU plane copy unless @p texture is STAGING (CPU memory by definition).
    /// @p keep_alive (the surface's owner, e.g. the decoded picture) is held
    /// until the queued copy has executed, so the host decoder cannot reuse
    /// the surface under it; E_INVALIDARG when null.
    [[nodiscard]] virtual u32 copy_surface_into(void* native_surface, std::shared_ptr<const void> keep_alive,
                                                GuestAddr texture) = 0;
    /// copy_surface_into into array slice @p slice (subresource @p slice of
    /// a one-mip texture array; the H.264 decoder's output array, M7 D1):
    /// the same timeline, keep-alive and STAGING rule. E_INVALIDARG for a
    /// slice outside the array.
    [[nodiscard]] virtual u32 copy_surface_to_slice(void* native_surface, std::shared_ptr<const void> keep_alive,
                                                    GuestAddr texture, u32 slice) = 0;
    /// Subresource @p sub in the contiguous layout (planar formats: luma
    /// rows then CbCr rows, all @p pitch apart; Learn DXGI_FORMAT NV12) into
    /// / from guest memory at @p guest, ordered after the immediate context's
    /// queued work. HRESULT.
    [[nodiscard]] virtual u32 read_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch) = 0;
    [[nodiscard]] virtual u32 write_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch) = 0;
    /// @p c on @p device's immediate-context timeline (after its queued
    /// work, before anything queued later), the output handed on as
    /// copy_surface_into's is. Formats in and out: NV12, P010, YUY2, AYUV,
    /// B8G8R8X8, B8G8R8A8, R10G10B10A2_UNORM, R16G16B16A16_FLOAT, in GPU
    /// memory (not STAGING, not mapped), both textures of @p device.
    /// E_INVALIDARG for anything else (another format, a texture of another
    /// device, a subresource or rectangle outside its texture, a rotation
    /// that is not a multiple of 90, source == destination); E_FAIL when the
    /// backend cannot run the conversion.
    [[nodiscard]] virtual u32 convert_video(GuestAddr device, const MfVideoConvert& c) = 0;
    /// Test hook: the host surface id behind @p texture's planes, 0 if none.
    [[nodiscard]] virtual u64 texture_surface_id(GuestAddr texture) = 0;
};

}  // namespace vitreo::winapi::mfplat
