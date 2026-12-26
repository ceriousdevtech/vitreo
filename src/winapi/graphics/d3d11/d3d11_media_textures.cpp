// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_media_textures.cpp
/// @brief D3D11Manager's Media Foundation members: recognising the device and
///        textures MF is handed, textures created for the decoders
///        (D3D11_BIND_DECODER allowed on this path only), NV12 / P010 textures
///        whose planes are a host decoder's IOSurface, the surface copy for
///        outputs the zero-copy form cannot carry, and the contiguous-layout
///        transfers of IMFDXGIBuffer.
///
/// Sources: Learn D3D11_TEXTURE2D_DESC / D3D11_BIND_FLAG (DECODER: "Set this
/// flag to indicate that a 2D texture is used to receive output from the
/// decoder API"), DXGI_FORMAT NV12 / P010 (contiguous layout: Y rows, then
/// interleaved CbCr rows at the same pitch), ID3D11DeviceContext::
/// CopyResource. Every entry takes the device lock, like a guest call.
#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/d3d11/d3d11_format_caps.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"

#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/format_converter.hpp"

#include <algorithm>
#include <mutex>
#include <vector>

namespace vitreo::winapi::inline d3d11 {

namespace {

constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kEFail = 0x80004005u;
constexpr u32 kEOutOfMemory = 0x8007000Eu;
constexpr u32 kBindDecoder = 0x200u;
constexpr u32 kBindShaderResource = 0x8u;
constexpr u32 kUsageDefault = 0u;
constexpr u32 kUsageStaging = 3u;

}  // namespace

D3D11Manager::Texture2D* D3D11Manager::media_texture_record(GuestAddr texture) {
    Texture2D* record = m_textures.find_live(texture);
    if (record == nullptr || record->volume || record->linear) return nullptr;
    return record;
}

GuestAddr D3D11Manager::media_device_of(GuestAddr unknown) {
    std::lock_guard lock(m_api_mutex);
    const auto it = m_interfaces.find(unknown);
    if (it == m_interfaces.end()) return 0;
    switch (it->second.type) {
    case InterfaceType::Device:
    case InterfaceType::D3D10Device:
    case InterfaceType::DxgiDevice:
    case InterfaceType::DeviceMultithread:
        break;
    default:
        return 0;  // the immediate context and its facets are not the device
    }
    const auto device = m_devices.find(it->second.owner);
    return device == m_devices.end() ? 0 : device->second.device_interface;
}

GuestAddr D3D11Manager::media_texture_of(GuestAddr unknown) {
    std::lock_guard lock(m_api_mutex);
    // The facets sit at fixed offsets from the texture object
    // (create_texture_2d): IDXGIResource +0x20, IDXGIKeyedMutex +0x28,
    // IDXGISurface +0x30.
    for (const GuestAddr offset : {GuestAddr{0}, GuestAddr{0x20}, GuestAddr{0x28}, GuestAddr{0x30}}) {
        if (unknown < offset) continue;
        Texture2D* t = media_texture_record(unknown - offset);
        if (t == nullptr) continue;
        if (unknown == t->interface_address || unknown == t->dxgi_resource_interface ||
            (t->keyed_mutex_interface != 0 && unknown == t->keyed_mutex_interface) ||
            unknown == t->dxgi_surface_interface) {
            return t->interface_address;
        }
    }
    return 0;
}

bool D3D11Manager::media_texture_desc(GuestAddr texture, MediaTextureDesc& out) {
    std::lock_guard lock(m_api_mutex);
    const Texture2D* t = media_texture_record(texture);
    if (t == nullptr) return false;
    out = MediaTextureDesc{t->desc.width,     t->desc.height, t->desc.mip_levels,
                           t->desc.array_size, t->desc.format, t->desc.usage,
                           t->desc.bind_flags, t->desc.cpu_access_flags, t->desc.misc_flags};
    return true;
}

GuestAddr D3D11Manager::media_texture_device(GuestAddr texture) {
    std::lock_guard lock(m_api_mutex);
    const Texture2D* t = media_texture_record(texture);
    if (t == nullptr) return 0;
    const auto device = m_devices.find(t->device_owner);
    return device == m_devices.end() ? 0 : device->second.device_interface;
}

u32 D3D11Manager::media_create_texture(GuestAddr device, const MediaTextureDesc& in, GuestAddr& out) {
    std::lock_guard lock(m_api_mutex);
    out = 0;
    const auto record = m_devices.find(device);
    if (record == m_devices.end() || in.mip_levels == 0) return kEInvalidArg;
    // ID3D11Device::CreateTexture2D's rules on the decoder-capable adapter
    // (the decoder caps, recorded mf_m7_gpu_probe "== M7 D3D11 caps"): the
    // decoders' own textures carry BIND_DECODER whatever the gate says to
    // guest CreateTexture2D, including the H.264 output arrays ("BIND_DECODER
    // array 23 -> 00000000").
    d3d11::FormatCapsContext caps = format_caps_context(record->second);
    caps.media_decoder = true;
    if (const char* violation = d3d11::texture_desc_violation(
            d3d11::TextureRuleDesc{
                .dimension = 2,
                .width = in.width,
                .height = in.height,
                .depth = 1,
                .mip_levels = in.mip_levels,
                .array_size = in.array_size,
                .format = in.format,
                .sample_count = 1,
                .sample_quality = 0,
                .usage = in.usage,
                .bind_flags = in.bind_flags,
                .cpu_access_flags = in.cpu_access_flags,
                .misc_flags = in.misc_flags,
                .initial_data = false,
                .layout = 0,
            },
            caps)) {
        d3d11_diag("media texture REJECT (%s) %ux%u fmt=%u usage=%u bind=0x%x cpu=0x%x misc=0x%x", violation,
                   in.width, in.height, in.format, in.usage, in.bind_flags, in.cpu_access_flags, in.misc_flags);
        return kEInvalidArg;
    }
    Texture2DDesc desc{};
    desc.width = in.width;
    desc.height = in.height;
    desc.mip_levels = in.mip_levels;
    desc.array_size = in.array_size;
    desc.format = in.format;
    desc.usage = in.usage;
    desc.bind_flags = in.bind_flags;
    desc.cpu_access_flags = in.cpu_access_flags;
    desc.misc_flags = in.misc_flags;
    out = create_texture_2d(device, desc, nullptr, 0);
    return out != 0 ? 0u : kEOutOfMemory;
}

u32 D3D11Manager::media_create_texture_over_surface(GuestAddr device, const MediaTextureDesc& in, void* surface,
                                                    std::shared_ptr<const void> keep_alive, GuestAddr& out) {
    std::lock_guard lock(m_api_mutex);
    out = 0;
    const auto record = m_devices.find(device);
    if (record == m_devices.end() || surface == nullptr) return kEInvalidArg;
    const ::vitreo::graphics::PixelFormat pixel = backend_texture_format(in.format, in.bind_flags);
    if (!::vitreo::graphics::is_planar_format(pixel) || in.usage != kUsageDefault || in.misc_flags != 0 ||
        in.cpu_access_flags != 0 || in.mip_levels != 1 || in.array_size != 1 ||
        (in.bind_flags & ~(kBindDecoder | kBindShaderResource)) != 0) {
        return kEInvalidArg;  // a description only a copy can carry
    }
    if (d3d11::texture_desc_violation(
            d3d11::TextureRuleDesc{.dimension = 2,
                                   .width = in.width,
                                   .height = in.height,
                                   .mip_levels = 1,
                                   .array_size = 1,
                                   .format = in.format,
                                   .usage = in.usage,
                                   .bind_flags = in.bind_flags & ~kBindDecoder},
            format_caps_context(record->second)) != nullptr) {
        return kEInvalidArg;
    }
    ::vitreo::graphics::BackendTexture2DDesc backend_desc{};
    backend_desc.width = in.width;
    backend_desc.height = in.height;
    backend_desc.pixel_format = pixel;
    backend_desc.shader_resource = (in.bind_flags & kBindShaderResource) != 0;
    auto backend = m_backend.create_texture_2d_over_surface(backend_desc, surface, std::move(keep_alive));
    if (!backend) return kEFail;
    Texture2DDesc desc{};
    desc.width = in.width;
    desc.height = in.height;
    desc.format = in.format;
    desc.usage = in.usage;
    desc.bind_flags = in.bind_flags;
    out = create_texture_2d(device, desc, nullptr, 0, 0, std::move(backend));
    return out != 0 ? 0u : kEOutOfMemory;
}

u32 D3D11Manager::media_copy_surface_into(void* surface, std::shared_ptr<const void> keep_alive, GuestAddr texture,
                                          u32 slice) {
    std::lock_guard lock(m_api_mutex);
    Texture2D* dst = media_texture_record(texture);
    if (dst == nullptr || surface == nullptr || !keep_alive || dst->desc.mip_levels != 1 ||
        slice >= dst->desc.array_size)
        return kEInvalidArg;
    // The source: a texture over the surface, kept with the destination (a
    // host decoder recycles a small pool of surfaces, so the next copy from
    // the same surface reuses it: no texture created per picture). It holds
    // the surface itself, not its owner; each copy hands @p keep_alive to the
    // source's backend until the queued copy has executed (the decoder would
    // otherwise decode a later picture into the surface first).
    GuestAddr source = 0;
    for (auto it = dst->media_sources.begin(); it != dst->media_sources.end(); ++it) {
        if (it->first != surface) continue;
        const Texture2D* cached = media_texture_record(it->second);
        if (cached != nullptr && cached->desc.width == dst->desc.width && cached->desc.height == dst->desc.height &&
            cached->desc.format == dst->desc.format) {
            source = it->second;
            std::rotate(it, it + 1, dst->media_sources.end());  // most recently used last
        }
        break;
    }
    if (source == 0) {
        MediaTextureDesc over{};
        over.width = dst->desc.width;
        over.height = dst->desc.height;
        over.format = dst->desc.format;
        over.usage = kUsageDefault;
        over.bind_flags = kBindShaderResource;
        const GuestAddr owner = dst->device_owner;
        const u32 hr = media_create_texture_over_surface(owner, over, surface, nullptr, source);
        if (hr != 0) return hr;
        // An internal reference replaces the creator's public one, so the
        // cache never holds the device.
        if (Texture2D* made = media_texture_record(source)) (void)made->ref_count.retain();
        (void)release_object(source);
        dst = media_texture_record(texture);  // the insert may have rehashed
        if (dst == nullptr) {
            (void)release_texture(source);
            return kEFail;
        }
        auto& sources = dst->media_sources;
        for (auto it = sources.begin(); it != sources.end();) {
            if (it->first == surface) {  // a stale entry of another shape
                (void)release_texture(it->second);
                it = sources.erase(it);
            } else {
                ++it;
            }
        }
        // Bounded: a decoder's pool is a few pictures beyond its DPB (at
        // most 16 frames); an old entry goes when a new surface comes.
        constexpr usize kMaxSources = 32;
        if (sources.size() >= kMaxSources) {
            (void)release_texture(sources.front().second);
            sources.erase(sources.begin());
        }
        sources.emplace_back(surface, source);
        ++m_media_source_creates;
    } else {
        ++m_media_source_reuses;
    }
    Texture2D* src = media_texture_record(source);
    dst = media_texture_record(texture);
    // A single texture: CopyResource. An array slice: CopySubresourceRegion
    // of the whole source into subresource @p slice (one mip per slice).
    const bool copied = src != nullptr && dst != nullptr &&
                        (dst->desc.array_size == 1 ? copy_texture_resource(*dst, *src)
                                                   : copy_texture_region(*dst, slice, 0, 0, 0, *src, 0, nullptr) ==
                                                         nullptr);
    if (src != nullptr && src->backend && src->backend->release_surface_owner_after_queued_work(keep_alive)) {
        keep_alive.reset();
    }
    // What a decoder hands on is submitted with the picture (ID3D11DeviceContext::
    // Flush's work: a shared texture's writes published, the recording handed
    // over), so outputs do not pile up in one recording.
    (void)publish_shared_writes();
    m_backend.flush();
    // A backend that cannot tie the owner to the queued copy: the copy has
    // executed before the owner goes.
    if (keep_alive) (void)m_backend.wait_idle();
    return copied ? 0u : kEFail;
}

u64 D3D11Manager::media_source_creates() const { return m_media_source_creates; }
u64 D3D11Manager::media_source_reuses() const { return m_media_source_reuses; }

bool D3D11Manager::media_subresource_shape(const Texture2D& t, u32 sub, u32& mip, u32& slice, usize& row_bytes,
                                           u32& rows) const {
    const u32 mips = t.desc.mip_levels;
    if (mips == 0 || sub >= mips * t.desc.array_size) return false;
    mip = sub % mips;
    slice = sub / mips;
    const auto format = ::vitreo::graphics::format_table(backend_format(t.desc.format));
    if (format.is_compressed || format.bytes_per_pixel == 0) return false;
    const u32 w = std::max(1u, t.desc.width >> mip);
    const u32 h = std::max(1u, t.desc.height >> mip);
    row_bytes = usize{w} * staging_bytes_per_pixel(t.desc.format, format.bytes_per_pixel);
    rows = dxgi_subresource_rows(t.desc.format, h);
    return true;
}

u32 D3D11Manager::media_read_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch) {
    std::lock_guard lock(m_api_mutex);
    Texture2D* t = media_texture_record(texture);
    u32 mip = 0, slice = 0, rows = 0;
    usize row_bytes = 0;
    if (t == nullptr || guest == 0 || !media_subresource_shape(*t, sub, mip, slice, row_bytes, rows) ||
        pitch < row_bytes)
        return kEInvalidArg;
    std::vector<u8> image(usize{pitch} * rows);
    if (t->desc.usage == kUsageStaging) {
        // CPU memory: what GPU -> staging copies queued is folded in first.
        resolve_staging_readbacks(*t, sub);
        acquire_shared_staging(*t);
        const auto& storage = t->subresources[sub];
        for (u32 r = 0; r < rows; ++r)
            std::memcpy(image.data() + usize{r} * pitch, t->shadow.data() + storage.offset + usize{r} * storage.row_pitch,
                        row_bytes);
    } else {
        // The backend's readback drains the recorded work first.
        if (!t->backend || !t->backend->readback_slice(mip, slice, image.data(), pitch)) return kEFail;
    }
    return m_memory.write_bytes(guest, reinterpret_cast<const Byte*>(image.data()), image.size()).is_ok() ? 0u
                                                                                                          : kEInvalidArg;
}

u32 D3D11Manager::media_write_subresource(GuestAddr texture, u32 sub, GuestAddr guest, u32 pitch) {
    std::lock_guard lock(m_api_mutex);
    Texture2D* t = media_texture_record(texture);
    u32 mip = 0, slice = 0, rows = 0;
    usize row_bytes = 0;
    if (t == nullptr || guest == 0 || !media_subresource_shape(*t, sub, mip, slice, row_bytes, rows) ||
        pitch < row_bytes)
        return kEInvalidArg;
    std::vector<u8> image(usize{pitch} * rows);
    if (m_memory.read_bytes(guest, reinterpret_cast<Byte*>(image.data()), image.size()).is_err()) return kEInvalidArg;
    if (t->desc.usage == kUsageStaging) {
        resolve_staging_readbacks(*t, sub);
        acquire_shared_staging(*t);
        const auto& storage = t->subresources[sub];
        for (u32 r = 0; r < rows; ++r)
            std::memcpy(t->shadow.data() + storage.offset + usize{r} * storage.row_pitch,
                        image.data() + usize{r} * pitch, row_bytes);
        if (t->shared_memory) t->shared_memory->note_written();
        return 0;
    }
    if (!t->backend || !t->backend->update_slice(mip, slice, image.data(), pitch)) return kEFail;
    return 0;
}

u32 D3D11Manager::media_set_surface_keep_alive(GuestAddr texture, std::shared_ptr<const void> keep_alive) {
    std::lock_guard lock(m_api_mutex);
    Texture2D* t = media_texture_record(texture);
    if (t == nullptr || !t->backend || t->backend->surface_id() == 0) return kEInvalidArg;
    return t->backend->replace_surface_owner(std::move(keep_alive)) ? 0u : kEFail;
}

u64 D3D11Manager::media_texture_surface_id(GuestAddr texture) {
    std::lock_guard lock(m_api_mutex);
    const Texture2D* t = media_texture_record(texture);
    return t != nullptr && t->backend ? t->backend->surface_id() : 0;
}

// ---- the Video Processor MFT's D3D11 mode -----------------------------------------------------
// Learn-only until mf_m4_d3d_video_probe: no recorded adapter has a D3D11
// video processor. Formats: Learn "Video Processor MFT" (the D3D11 formats a
// VideoProcessorBlt reads and writes) mapped as DXGI_FORMAT values.

namespace {

/// The backend video layout of a DXGI format, false for any other.
bool media_video_layout(u32 dxgi, ::vitreo::graphics::VideoLayout& layout, bool& opaque, u32& rgb_bits) {
    opaque = false;
    rgb_bits = 8;
    switch (dxgi) {
        case 87: layout = ::vitreo::graphics::VideoLayout::Rgb; return true;  // B8G8R8A8_UNORM
        case 88: layout = ::vitreo::graphics::VideoLayout::Rgb; opaque = true; return true;  // B8G8R8X8_UNORM
        case 24: layout = ::vitreo::graphics::VideoLayout::Rgb; rgb_bits = 10; return true;  // R10G10B10A2_UNORM
        case 10: layout = ::vitreo::graphics::VideoLayout::Rgb; rgb_bits = 0; return true;   // R16G16B16A16_FLOAT
        case 103: layout = ::vitreo::graphics::VideoLayout::Nv12; return true;
        case 104: layout = ::vitreo::graphics::VideoLayout::P010; return true;
        case 100: layout = ::vitreo::graphics::VideoLayout::Ayuv; return true;
        case 107: layout = ::vitreo::graphics::VideoLayout::Yuy2; return true;
        default: return false;
    }
}

}  // namespace

u32 D3D11Manager::media_convert_video(GuestAddr device, const MediaVideoConvert& c) {
    std::lock_guard lock(m_api_mutex);
    Texture2D* src = media_texture_record(c.src_texture);
    Texture2D* dst = media_texture_record(c.dst_texture);
    if (src == nullptr || dst == nullptr || src == dst || m_devices.find(device) == m_devices.end() ||
        src->device_owner != device || dst->device_owner != device)
        return kEInvalidArg;
    const auto gpu = [](const Texture2D& t) {
        return t.backend && t.desc.usage != kUsageStaging && t.desc.sample_count <= 1 &&
               std::none_of(t.subresources.begin(), t.subresources.end(),
                            [](const Texture2D::SubresourceStorage& s) { return s.mapped; });
    };
    if (!gpu(*src) || !gpu(*dst)) return kEInvalidArg;
    ::vitreo::graphics::VideoConvertDesc d{};
    const auto side = [](const Texture2D& t, u32 sub, const i32* rect, u8 matrix, bool full, u32 siting,
                         ::vitreo::graphics::VideoConvertSide& s) {
        const u32 mips = std::max(1u, t.desc.mip_levels);
        if (sub >= mips * std::max(1u, t.desc.array_size)) return false;
        if (!media_video_layout(t.desc.format, s.layout, s.opaque, s.rgb_bits)) return false;
        s.texture = t.backend.get();
        s.mip = sub % mips;
        s.slice = sub / mips;
        s.width = std::max(1u, t.desc.width >> s.mip);
        s.height = std::max(1u, t.desc.height >> s.mip);
        for (int i = 0; i < 4; ++i) s.rect[i] = rect[i];
        s.matrix = matrix;
        s.full_range = full;
        s.chroma_siting = siting;
        const i32* r = rect;
        return r[0] >= 0 && r[1] >= 0 && r[2] > r[0] && r[3] > r[1] && r[2] <= static_cast<i32>(s.width) &&
               r[3] <= static_cast<i32>(s.height) && matrix <= 3;
    };
    if (!side(*src, c.src_sub, c.src_rect, c.src_matrix, c.src_full_range, c.src_siting, d.src) ||
        !side(*dst, c.dst_sub, c.dst_rect, c.dst_matrix, c.dst_full_range, c.dst_siting, d.dst))
        return kEInvalidArg;
    if (c.rotation != 0 && c.rotation != 90 && c.rotation != 180 && c.rotation != 270) return kEInvalidArg;
    d.rotation = c.rotation;
    d.mirror_h = c.mirror_h;
    d.mirror_v = c.mirror_v;
    d.border_argb = c.border_argb;
    if (!m_backend.convert_video_planes(d)) return kEFail;
    // Handed on with the picture, as media_copy_surface_into's output.
    (void)publish_shared_writes();
    m_backend.flush();
    return 0u;
}

}  // namespace vitreo::winapi::d3d11
