// SPDX-License-Identifier: LGPL-2.1-only
//
// A fake D3D11 owner for the Media Foundation tests on both bitnesses. Devices
// and textures are FakeGuestObjects of MfPlatformFixture (their
// QueryInterface, AddRef and Release are the guest COM calls MF makes through
// MfRuntime::call); FakeD3D11Bridge is the MfD3D11Bridge over them. Textures
// keep their bytes in host memory in the contiguous layout (Learn DXGI_FORMAT
// NV12: Y rows, then CbCr rows at the same pitch), so a test reads what
// IMFDXGIBuffer wrote back.
#pragma once

#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mf_d3d11_bridge.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"
#include "media/codec/pixel_convert.hpp"

#include <map>
#include <mutex>
#include <vector>

namespace vitreo::winapi::mftest {

class FakeD3D11Bridge final : public MfD3D11Bridge {
public:
    struct Texture {
        GuestAddr device{0};
        MfTextureDesc desc{};
        std::vector<u8> bytes;  // every subresource, contiguous, row = width * bpp
        void* surface{nullptr};
        u64 surface_id{0};
        std::shared_ptr<const void> keep_alive;
        /// copy_surface_to_slice: the picture copied into each slice.
        std::map<u32, std::shared_ptr<const void>> slice_keep;
    };
    struct Calls {
        u32 create{0}, create_over_surface{0}, copy_surface{0}, copy_slice{0}, read{0}, write{0}, convert{0}, set_keep_alive{0};
    };

    explicit FakeD3D11Bridge(MfPlatformFixture& fx) : m_fx(fx) {}

    // ---- fakes ------------------------------------------------------------
    /// A device answering ID3D11Device, IDXGIDevice and ID3D10Multithread
    /// (one identity: each QI hands back the same pointer), with @p refs
    /// references (the probe's device: its creator's and the immediate
    /// context's). One fake answers every interface's slots, so the
    /// ID3D10Multithread protection flag (whose slots 5 / 6 collide with
    /// ID3D11Device's) is host state here: protected_flag.
    GuestAddr make_device(u32 refs = 1) {
        using namespace mfdxgi;
        const GuestAddr d = m_fx.make_fake({kIidID3D11Device, kIidIDXGIDevice, kIidID3D10Multithread});
        auto& f = m_fx.fake(d);
        f.refs = refs;
        protected_flag[d] = 1;
        // ID3D11Device::CreateTexture2D(desc, initial, out) (slot 5) as the
        // guest sees it while the gate is off (and as winoracle's adapter answered):
        // D3D11_BIND_DECODER and NV12 / P010 arrays refused.
        f.slots[5] = [this, d](Marshaler& m, const u64* a, usize) -> u32 {
            const GuestAddr desc = static_cast<GuestAddr>(a[1]);
            const GuestAddr out = static_cast<GuestAddr>(a[3]);
            u32 v[11] = {};
            for (u32 i = 0; i < 11; ++i) v[i] = m.read_u32(desc + 4 * i).value_or(0);
            const MfTextureDesc td{v[0], v[1], std::max(1u, v[2]), std::max(1u, v[3]), v[4], v[7], v[8], v[9], v[10]};
            ++guest_creates;
            if ((td.bind_flags & 0x200u) != 0 || (planar(td.format) && td.array_size != 1) || bytes_per_pixel(td.format) == 0) {
                if (out) (void)m.write_ptr(out, 0);
                return E_INVALIDARG_HR;
            }
            const GuestAddr t = make_texture(d, td);
            if (out) (void)m.write_ptr(out, t);
            return S_OK_HR;
        };
        std::lock_guard<std::mutex> lock(m_mu);
        m_devices.insert(d);
        return d;
    }
    /// A texture of @p desc on @p device (answers ID3D11Texture2D,
    /// ID3D11Resource, IDXGISurface, IDXGIResource; one identity).
    GuestAddr make_texture(GuestAddr device, const MfTextureDesc& desc) {
        using namespace mfdxgi;
        const GuestAddr t = m_fx.make_fake({kIidID3D11Texture2D, kIidID3D11Resource, kIidIDXGISurface, kIidIDXGIResource,
                                            kIidID3D11DeviceChild});
        Texture tex;
        tex.device = device;
        tex.desc = desc;
        tex.bytes.assign(total_bytes(desc), 0);
        std::lock_guard<std::mutex> lock(m_mu);
        m_textures[t] = std::move(tex);
        return t;
    }
    Texture& texture(GuestAddr t) {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_textures.at(t);
    }
    /// Surfaces create_texture_over_surface accepts (all when empty).
    std::set<void*> accepted_surfaces;
    bool accept_all_surfaces{true};
    Calls calls;
    std::atomic<u32> guest_creates{0};
    std::map<GuestAddr, u32> protected_flag;

    static u32 bytes_per_pixel(u32 format) {
        switch (format) {
            case mfdxgi::kDxgiFormatNV12: return 1;
            case mfdxgi::kDxgiFormatP010: return 2;
            case mfdxgi::kDxgiFormatB8G8R8A8Unorm: return 4;
            case 88: return 4;  // B8G8R8X8_UNORM
            case 28: return 4;  // R8G8B8A8_UNORM
            case 24: return 4;  // R10G10B10A2_UNORM
            case 10: return 8;  // R16G16B16A16_FLOAT
            case 100: return 4; // AYUV
            case 107: return 2; // YUY2 (bytes per pixel of the picture)
            default: return 0;
        }
    }
    static bool planar(u32 format) { return format == mfdxgi::kDxgiFormatNV12 || format == mfdxgi::kDxgiFormatP010; }
    static usize sub_bytes(const MfTextureDesc& d, u32 mip) {
        const u32 w = std::max(1u, d.width >> mip), h = std::max(1u, d.height >> mip);
        return usize{w} * bytes_per_pixel(d.format) * (planar(d.format) ? h + h / 2 : h);
    }
    static usize total_bytes(const MfTextureDesc& d) {
        usize n = 0;
        for (u32 mip = 0; mip < d.mip_levels; ++mip) n += sub_bytes(d, mip);
        return n * d.array_size;
    }
    static usize sub_offset(const MfTextureDesc& d, u32 sub) {
        usize off = 0;
        for (u32 s = 0; s < sub; ++s) off += sub_bytes(d, s % d.mip_levels);
        return off;
    }

    // ---- MfD3D11Bridge ----------------------------------------------------
    GuestAddr device_of(GuestAddr unknown) override {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_devices.count(unknown) ? unknown : 0;
    }
    GuestAddr texture_of(GuestAddr unknown) override {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_textures.count(unknown) ? unknown : 0;
    }
    bool texture_desc(GuestAddr texture, MfTextureDesc& out) override {
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_textures.find(texture);
        if (it == m_textures.end()) return false;
        out = it->second.desc;
        return true;
    }
    GuestAddr texture_device(GuestAddr texture) override {
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_textures.find(texture);
        return it == m_textures.end() ? 0 : it->second.device;
    }
    u32 create_texture(GuestAddr device, const MfTextureDesc& desc, GuestAddr& out) override {
        ++calls.create;
        out = 0;
        if (device_of(device) == 0) return E_INVALIDARG_HR;
        // CreateTexture2D's rules this fake models: a known format, even
        // planar extents, and no NV12 / P010 array (recorded on winoracle:
        // "CreateTexture2D NV12 176x144 array 4 -> 80070057") except a
        // BIND_DECODER one on the decoder caps (winoracle-gpu
        // "BIND_DECODER array 23 -> 00000000"); DECODER with RENDER_TARGET
        // is refused ("BIND_DECODER|RENDER_TARGET -> 80070057").
        const bool decoder = (desc.bind_flags & mfdxgi::kBindDecoder) != 0;
        if (bytes_per_pixel(desc.format) == 0 || desc.width == 0 || desc.height == 0 ||
            (decoder && (desc.bind_flags & 0x20u) != 0) ||
            (planar(desc.format) && (desc.width % 2 || desc.height % 2 || (desc.array_size != 1 && !decoder))))
            return E_INVALIDARG_HR;
        out = make_texture(device, desc);
        return S_OK_HR;
    }
    u32 create_texture_over_surface(GuestAddr device, const MfTextureDesc& desc, void* native_surface,
                                    std::shared_ptr<const void> keep_alive, GuestAddr& out) override {
        ++calls.create_over_surface;
        out = 0;
        if (!accept_all_surfaces && accepted_surfaces.count(native_surface) == 0) return 0x80004005u;  // E_FAIL
        const u32 hr = create_texture(device, desc, out);
        if (hr != S_OK_HR) return hr;
        --calls.create;
        Texture& t = texture(out);
        t.surface = native_surface;
        t.keep_alive = std::move(keep_alive);
        return S_OK_HR;
    }
    u32 set_surface_keep_alive(GuestAddr texture, std::shared_ptr<const void> keep_alive) override {
        ++calls.set_keep_alive;
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_textures.find(texture);
        if (it == m_textures.end() || it->second.surface == nullptr) return E_INVALIDARG_HR;
        it->second.keep_alive = std::move(keep_alive);
        return S_OK_HR;
    }
    u32 copy_surface_into(void* native_surface, std::shared_ptr<const void> keep_alive, GuestAddr texture) override {
        ++calls.copy_surface;
        return native_surface != nullptr && keep_alive && texture_of(texture) != 0 ? S_OK_HR : E_INVALIDARG_HR;
    }
    u32 copy_surface_to_slice(void* native_surface, std::shared_ptr<const void> keep_alive, GuestAddr texture,
                              u32 slice) override {
        ++calls.copy_slice;
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_textures.find(texture);
        if (native_surface == nullptr || !keep_alive || it == m_textures.end() || it->second.desc.mip_levels != 1 ||
            slice >= it->second.desc.array_size)
            return E_INVALIDARG_HR;
        it->second.slice_keep[slice] = std::move(keep_alive);
        return S_OK_HR;
    }
    u32 read_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch) override {
        ++calls.read;
        std::vector<u8> image;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            auto it = m_textures.find(texture);
            if (it == m_textures.end()) return E_INVALIDARG_HR;
            const MfTextureDesc& d = it->second.desc;
            if (sub >= d.mip_levels * d.array_size) return E_INVALIDARG_HR;
            const u32 mip = sub % d.mip_levels;
            const u32 w = std::max(1u, d.width >> mip), h = std::max(1u, d.height >> mip);
            const usize row = usize{w} * bytes_per_pixel(d.format);
            const u32 rows = planar(d.format) ? h + h / 2 : h;
            if (pitch < row) return E_INVALIDARG_HR;
            image.assign(usize{pitch} * rows, 0);
            const usize off = sub_offset(d, sub);
            for (u32 r = 0; r < rows; ++r)
                std::memcpy(image.data() + usize{r} * pitch, it->second.bytes.data() + off + usize{r} * row, row);
        }
        return m_fx.memory.write_bytes(guest, image.data(), image.size()).is_ok() ? S_OK_HR : E_INVALIDARG_HR;
    }
    u32 write_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch) override {
        ++calls.write;
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_textures.find(texture);
        if (it == m_textures.end()) return E_INVALIDARG_HR;
        const MfTextureDesc& d = it->second.desc;
        if (sub >= d.mip_levels * d.array_size) return E_INVALIDARG_HR;
        const u32 mip = sub % d.mip_levels;
        const u32 w = std::max(1u, d.width >> mip), h = std::max(1u, d.height >> mip);
        const usize row = usize{w} * bytes_per_pixel(d.format);
        const u32 rows = planar(d.format) ? h + h / 2 : h;
        if (pitch < row) return E_INVALIDARG_HR;
        const usize off = sub_offset(d, sub);
        for (u32 r = 0; r < rows; ++r)
            if (m_fx.memory.read_bytes(guest + usize{r} * pitch, it->second.bytes.data() + off + usize{r} * row, row).is_err())
                return E_INVALIDARG_HR;
        return S_OK_HR;
    }
    /// The conversion on the CPU (media::convert_image over the stored
    /// bytes), so a D3D-mode output can be compared with the system-memory
    /// one. Every call is kept.
    std::vector<MfVideoConvert> converts;
    /// When non-zero, convert_video answers this HRESULT and converts nothing.
    u32 convert_result{0};
    static bool media_format(u32 dxgi, vitreo::media::PixelFormat& f) {
        switch (dxgi) {
            case mfdxgi::kDxgiFormatNV12: f = vitreo::media::PixelFormat::NV12; return true;
            case mfdxgi::kDxgiFormatP010: f = vitreo::media::PixelFormat::P010; return true;
            case mfdxgi::kDxgiFormatB8G8R8A8Unorm: f = vitreo::media::PixelFormat::ARGB32; return true;
            case 88: f = vitreo::media::PixelFormat::RGB32; return true;
            case 24: f = vitreo::media::PixelFormat::A2R10G10B10; return true;
            case 10: f = vitreo::media::PixelFormat::A16B16G16R16F; return true;
            case 100: f = vitreo::media::PixelFormat::AYUV; return true;
            case 107: f = vitreo::media::PixelFormat::YUY2; return true;
            default: return false;
        }
    }
    u32 convert_video(GuestAddr device, const MfVideoConvert& c) override {
        ++calls.convert;
        std::lock_guard<std::mutex> lock(m_mu);
        converts.push_back(c);
        if (convert_result != 0) return convert_result;
        auto si = m_textures.find(c.src_texture), di = m_textures.find(c.dst_texture);
        if (si == m_textures.end() || di == m_textures.end() || si == di || si->second.device != device ||
            di->second.device != device || c.src_sub != 0 || c.dst_sub != 0)
            return E_INVALIDARG_HR;
        vitreo::media::PixelFormat sf{}, df{};
        if (!media_format(si->second.desc.format, sf) || !media_format(di->second.desc.format, df)) return E_INVALIDARG_HR;
        const MfTextureDesc& sd = si->second.desc;
        const MfTextureDesc& dd = di->second.desc;
        vitreo::media::PixelImage in, out;
        if (!vitreo::media::pixel_layout(sf, sd.width, sd.height, i64{sd.width} * bytes_per_pixel(sd.format),
                                 si->second.bytes.data(), in, nullptr) ||
            !vitreo::media::pixel_layout(df, dd.width, dd.height, i64{dd.width} * bytes_per_pixel(dd.format),
                                 di->second.bytes.data(), out, nullptr))
            return E_INVALIDARG_HR;
        vitreo::media::ConvertParams p;
        p.in.matrix = static_cast<vitreo::media::ColorSpec::Matrix>(c.src_matrix);
        p.out.matrix = static_cast<vitreo::media::ColorSpec::Matrix>(c.dst_matrix);
        p.in.full_range = c.src_full_range;
        p.out.full_range = c.dst_full_range;
        p.in.chroma_siting = c.src_siting;
        p.out.chroma_siting = c.dst_siting;
        p.src_rect = {c.src_rect[0], c.src_rect[1], c.src_rect[2], c.src_rect[3]};
        p.dst_rect = {c.dst_rect[0], c.dst_rect[1], c.dst_rect[2], c.dst_rect[3]};
        p.rotation = c.rotation;
        p.mirror_h = c.mirror_h;
        p.mirror_v = c.mirror_v;
        p.border_argb = c.border_argb;
        return vitreo::media::convert_image(in, out, p) ? S_OK_HR : 0x80004005u;
    }
    u64 texture_surface_id(GuestAddr texture) override {
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_textures.find(texture);
        return it == m_textures.end() ? 0 : it->second.surface_id;
    }

private:
    MfPlatformFixture& m_fx;
    std::mutex m_mu;
    std::set<GuestAddr> m_devices;
    std::map<GuestAddr, Texture> m_textures;
};

}  // namespace vitreo::winapi::mftest
