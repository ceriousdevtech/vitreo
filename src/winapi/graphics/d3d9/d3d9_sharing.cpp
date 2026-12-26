// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_sharing.cpp
/// @brief D3D9 shared resources: the pSharedHandle of the Create* calls.
///
/// Learn, "Feature Summary (Direct3D 9 for Windows Vista)", Sharing
/// Resources: a resource created in D3DPOOL_DEFAULT with pSharedHandle
/// pointing at NULL is shared and the call returns its handle; a Create*
/// call with pSharedHandle pointing at that handle opens it, on any device
/// of any process. The opening API must match the creating one, the pool
/// must be D3DPOOL_DEFAULT, the dimensions must be the creator's, and only
/// the creator may lock the resource.
///
/// The storage is the shared backend's (GraphicsBackendDevice::
/// open_shared_resource, the same one D3D11 / DXGI sharing uses): a
/// single-image texture's IOSurface, or a canonical store every process
/// mirrors. The creator's D3D9 description travels with it
/// (d3d9_shared_metadata) so an opening is checked against it. The handle
/// values are global (the DXGI "KMT" form), so they open in another
/// process as they are.
///
/// Shared 2D textures and render targets are implemented. Depth-stencil
/// surfaces, offscreen plain surfaces, cube and volume textures and vertex
/// and index buffers refuse a share request (refuse_shared_kind); the d3d9
/// contract doc records it.

#include "winapi/graphics/d3d9/d3d9_state.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"

#include <array>
#include <cstring>
#include <unistd.h>

namespace vitreo::winapi::inline d3d9 {
namespace {

/// d3d9_shared_metadata layout.
struct SharedRecord {
    static constexpr u32 kMagic = 0x52533944u;  // 'D9SR'
    static constexpr u32 kVersion = 1u;
    u32 magic{0};
    u32 version{0};
    u32 kind{0};
    u32 width{0};
    u32 height{0};
    u32 levels{0};
    u32 format{0};
    u32 usage{0};
    u32 pool{0};
    u32 multisample{0};
    u32 multisample_quality{0};
    u32 lockable{0};
    u32 creator_pid{0};
    u32 reserved{0};
};

/// KMT handles: bit 30 set, bit 31 clear (d3d11_sharing.cpp uses the same
/// form, above every kernel-handle value and below the pseudo handles).
constexpr u64 kKmtTag = 0x40000000u;
constexpr u64 kKmtMask = 0xC0000000u;

} // namespace

std::vector<u8> d3d9_shared_metadata(const D3d9SharedDesc& desc) {
    SharedRecord record{};
    record.magic = SharedRecord::kMagic;
    record.version = SharedRecord::kVersion;
    record.kind = static_cast<u32>(desc.kind);
    record.width = desc.width;
    record.height = desc.height;
    record.levels = desc.levels;
    record.format = desc.format;
    record.usage = desc.usage;
    record.pool = desc.pool;
    record.multisample = desc.multisample;
    record.multisample_quality = desc.multisample_quality;
    record.lockable = desc.lockable ? 1u : 0u;
    record.creator_pid = static_cast<u32>(::getpid());
    std::vector<u8> bytes(sizeof(record));
    std::memcpy(bytes.data(), &record, sizeof(record));
    return bytes;
}

bool d3d9_parse_shared_metadata(const std::vector<u8>& bytes,
                                D3d9SharedDesc& desc) {
    SharedRecord record{};
    if (bytes.size() < sizeof(record)) return false;
    std::memcpy(&record, bytes.data(), sizeof(record));
    if (record.magic != SharedRecord::kMagic ||
        record.version != SharedRecord::kVersion) {
        return false;
    }
    desc.kind = static_cast<D3d9SharedKind>(record.kind);
    desc.width = record.width;
    desc.height = record.height;
    desc.levels = record.levels;
    desc.format = record.format;
    desc.usage = record.usage;
    desc.pool = record.pool;
    desc.multisample = record.multisample;
    desc.multisample_quality = record.multisample_quality;
    desc.lockable = record.lockable != 0;
    return true;
}

u64 d3d9_shared_handle_value(u64 id) noexcept {
    return id != 0 && (id & ~(kKmtTag - 1)) == 0 ? (kKmtTag | id) : 0u;
}

u64 d3d9_shared_handle_id(u64 handle) noexcept {
    if (handle > 0xFFFFFFFFull) return 0;
    return (handle & kKmtMask) == kKmtTag ? (handle & ~kKmtMask) : 0u;
}

u32 D3D9Manager::refuse_shared_kind(const char* api) {
    d3d9_log_unimplemented_once(
        api, "shared resource (pSharedHandle) of this kind: only 2D textures "
             "and render targets have shareable storage");
    return D3DERR_NOTAVAILABLE;
}

u32 D3D9Manager::read_share_request(Marshaler& m, u32 device,
                                    GuestAddr handle_address, u32 pool,
                                    const D3d9SharedDesc& desc,
                                    D3d9ShareRequest& request) {
    (void)device;
    request = {};
    if (handle_address == 0) return D3D_OK;
    const auto handle = m.read_ptr(handle_address);
    if (handle.is_err()) return D3DERR_INVALIDCALL;
    request.requested = true;
    request.handle_address = handle_address;
    request.handle = handle.value();
    // Learn: a shared resource is created in, and opened with,
    // D3DPOOL_DEFAULT.
    if (pool != D3DPOOL_DEFAULT) return D3DERR_INVALIDCALL;
    if (m_backend == nullptr || !m_backend->available()) {
        return D3DERR_NOTAVAILABLE;
    }
    const bool shareable_kind = desc.kind == D3d9SharedKind::Texture ||
                                desc.kind == D3d9SharedKind::RenderTarget;
    if (!shareable_kind) return D3D_OK;  // the caller refuses the kind
    if (request.handle == 0) {
        // Creating: the storage must be one the backend can share.
        const auto format = d3d9_backend_format(desc.format);
        if (format == ::vitreo::graphics::PixelFormat::Unknown ||
            !m_backend->supports_shared_texture(format) ||
            desc.multisample != D3DMULTISAMPLE_NONE) {
            d3d9_log_unimplemented_once(
                "d3d9!Create* (pSharedHandle)",
                "shared storage of this format / multisampled shape");
            return D3DERR_NOTAVAILABLE;
        }
        return D3D_OK;
    }
    // Opening: the handle must name live shared storage whose creator made
    // the same kind of resource with the same description.
    const u64 id = d3d9_shared_handle_id(request.handle);
    if (id == 0) return D3DERR_INVALIDCALL;
    auto opening = m_backend->open_shared_resource(id);
    D3d9SharedDesc created{};
    if (opening.kind !=
            ::vitreo::graphics::GraphicsBackendDevice::SharedOpening::Kind::
                Texture2D ||
        !opening.texture_2d || !opening.texture_2d->valid() ||
        !d3d9_parse_shared_metadata(opening.metadata, created) ||
        created.kind != desc.kind || created.width != desc.width ||
        created.height != desc.height || created.levels != desc.levels ||
        created.format != desc.format || created.usage != desc.usage ||
        created.multisample != desc.multisample) {
        return D3DERR_INVALIDCALL;
    }
    request.opened = std::move(opening.texture_2d);
    return D3D_OK;
}

u32 D3D9Manager::publish_shared_handle(
    Marshaler& m, const D3d9ShareRequest& request,
    ::vitreo::graphics::BackendTexture2D& texture) {
    const u64 value = d3d9_shared_handle_value(texture.export_shared());
    if (value == 0) {
        d3d9_log_unimplemented_once("d3d9!Create* (pSharedHandle)",
                                    "backend gave no shareable storage id");
        return D3DERR_NOTAVAILABLE;
    }
    if (m.write_ptr(request.handle_address, value).is_err()) {
        return D3DERR_INVALIDCALL;
    }
    return D3D_OK;
}

u32 D3D9Manager::attach_shared_surface(Marshaler& m, SurfaceState& surface,
                                       D3d9ShareRequest& request,
                                       const D3d9SharedDesc& desc) {
    if (request.opened) {
        surface.backend = std::move(request.opened);
        surface.shared_opening = true;
        return D3D_OK;
    }
    ::vitreo::graphics::BackendTexture2DDesc backend_desc{};
    backend_desc.width = desc.width;
    backend_desc.height = desc.height;
    backend_desc.mip_levels = 1;
    backend_desc.array_size = 1;
    backend_desc.pixel_format = d3d9_backend_format(desc.format);
    backend_desc.shader_resource = true;
    backend_desc.render_target = true;
    backend_desc.shareable = true;
    backend_desc.shared_metadata = d3d9_shared_metadata(desc);
    auto backend = m_backend->create_texture_2d(backend_desc, nullptr, 0);
    if (!backend || !backend->valid()) return D3DERR_OUTOFVIDEOMEMORY;
    const std::array<float, 4> black{0.0f, 0.0f, 0.0f, 1.0f};
    (void)backend->clear_render_target(black);
    const u32 hr = publish_shared_handle(m, request, *backend);
    if (hr != D3D_OK) return hr;
    // The render target's colour storage is the shared one from now on.
    surface.backend = std::move(backend);
    return D3D_OK;
}

} // namespace vitreo::winapi::d3d9
