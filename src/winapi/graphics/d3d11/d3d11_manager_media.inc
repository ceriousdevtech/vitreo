// SPDX-License-Identifier: LGPL-2.1-only
// @file d3d11_manager_media.inc
// @brief D3D11Manager class body, part 18: the Media Foundation members
//   (d3d11_media_textures.cpp), public, reached through D3D11MediaBridge
//   only.
//
// A fragment of the D3D11Manager definition in d3d11.hpp, which
// includes it inside the class, last; not a standalone header.

public:
    /// D3D11_TEXTURE2D_DESC without SampleDesc (always 1/0).
    struct MediaTextureDesc {
        u32 width{0}, height{0}, mip_levels{1}, array_size{1}, format{0};
        u32 usage{0}, bind_flags{0}, cpu_access_flags{0}, misc_flags{0};
    };
    /// The ID3D11Device* of the device @p unknown is a device-level facet
    /// of, 0 otherwise.
    [[nodiscard]] GuestAddr media_device_of(GuestAddr unknown);
    /// The ID3D11Texture2D* of the 2D texture @p unknown is a facet of, 0
    /// otherwise (1D and 3D textures, buffers, views).
    [[nodiscard]] GuestAddr media_texture_of(GuestAddr unknown);
    [[nodiscard]] bool media_texture_desc(GuestAddr texture, MediaTextureDesc& out);
    [[nodiscard]] GuestAddr media_texture_device(GuestAddr texture);
    /// CreateTexture2D's descriptor rules (texture_desc_violation) with
    /// D3D11_BIND_DECODER allowed; the stored description keeps the bit.
    [[nodiscard]] u32 media_create_texture(GuestAddr device, const MediaTextureDesc& desc, GuestAddr& out);
    /// A texture whose planes are @p surface's
    /// (GraphicsBackendDevice::create_texture_2d_over_surface).
    [[nodiscard]] u32 media_create_texture_over_surface(GuestAddr device, const MediaTextureDesc& desc,
                                                        void* surface, std::shared_ptr<const void> keep_alive,
                                                        GuestAddr& out);
    /// The owner a media_create_texture_over_surface texture keeps
    /// (BackendTexture2D::replace_surface_owner); E_INVALIDARG for any other
    /// texture.
    [[nodiscard]] u32 media_set_surface_keep_alive(GuestAddr texture, std::shared_ptr<const void> keep_alive);
    /// @p surface's planes into array slice @p slice of the one-mip
    /// @p texture (CopyResource from a transient texture over the surface
    /// for a single texture, CopySubresourceRegion into the slice for an
    /// array; the transient holds @p keep_alive until the queued copy has
    /// executed).
    [[nodiscard]] u32 media_copy_surface_into(void* surface, std::shared_ptr<const void> keep_alive,
                                              GuestAddr texture, u32 slice = 0);
    /// media_copy_surface_into's source textures created / reused (the
    /// per-destination cache over recycled surfaces; test hooks).
    [[nodiscard]] u64 media_source_creates() const;
    [[nodiscard]] u64 media_source_reuses() const;
    std::atomic<u64> m_media_source_creates{0}, m_media_source_reuses{0};
    [[nodiscard]] u32 media_read_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch);
    [[nodiscard]] u32 media_write_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch);
    [[nodiscard]] u64 media_texture_surface_id(GuestAddr texture);
    /// MfVideoConvert (winapi/media/mfplat/mf_d3d11_bridge.hpp) without the
    /// winapi/media include.
    struct MediaVideoConvert {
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
    /// GraphicsBackendDevice::convert_video_planes between two GPU textures
    /// of @p device (the Video Processor MFT's D3D11 mode).
    [[nodiscard]] u32 media_convert_video(GuestAddr device, const MediaVideoConvert& c);

private:
    /// The texture record of @p texture's ID3D11Texture2D interface, or null.
    [[nodiscard]] Texture2D* media_texture_record(GuestAddr texture);
    /// The contiguous bytes of one subresource: element bytes per pixel and
    /// rows (planar formats: luma plus chroma rows).
    [[nodiscard]] bool media_subresource_shape(const Texture2D& texture, u32 sub, u32& mip, u32& slice,
                                               usize& row_bytes, u32& rows) const;
