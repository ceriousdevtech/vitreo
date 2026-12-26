// SPDX-License-Identifier: LGPL-2.1-only
//
// GraphicsBackendDevice::create_texture_2d_over_surface on Metal: a planar
// NV12 / P010 texture whose luma and chroma planes are planes 0 and 1 of an
// external IOSurface (a VideoToolbox frame), with no copy.
//
// Sources: Apple Metal -[MTLDevice newTextureWithDescriptor:iosurface:plane:]
// (the descriptor's pixel format must match the plane's element size; the
// texture shares the surface's memory, Shared storage); IOSurface
// IOSurfaceGetPlaneCount / GetPixelFormat / GetBaseAddress(OfPlane) /
// GetBytesPerRowOfPlane / GetAllocSize; CoreVideo pixel formats '420v' /
// '420f' (8-bit 4:2:0 biplanar) and 'x420' / 'xf20' (10-bit, value in the
// high bits, the DXGI P010 layout); Learn DXGI_FORMAT NV12 / P010 (luma
// height rows, then CbCr height/2 rows; even width and height).
//
// The surface may report a smaller extent than the description: a decoder
// pads its picture to the coded size inside the allocation (host fact,
// tests/media/test_vt_surface.mm). Each plane is checked against the
// allocation itself: plane 0's last coded row must end before plane 1
// starts, plane 1's before the allocation ends.

#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include "graphics/metal/metal_backend_texture_2d.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#include <cstdio>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::graphics {

namespace {

// '420v' '420f' 'x420' 'xf20' (CoreVideo kCVPixelFormatType_420YpCbCr8BiPlanar
// VideoRange / FullRange, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange /
// FullRange).
constexpr OSType k420v = 0x34323076u;
constexpr OSType k420f = 0x34323066u;
constexpr OSType kx420 = 0x78343230u;
constexpr OSType kxf20 = 0x78663230u;

std::unique_ptr<MetalBackendTexture2D> refuse(const char* why) {
    static std::mutex mu;
    static std::set<std::string> said;
    std::lock_guard<std::mutex> lock(mu);
    if (said.insert(why).second) std::fprintf(stderr, "[vitreo] graphics: surface texture refused: %s\n", why);
    return nullptr;
}

}  // namespace

MetalTexture::MetalTexture(void* device, void* iosurface, u32 plane, const TextureDesc& desc) : m_desc(desc) {
    id<MTLDevice> mtl_device = (__bridge id<MTLDevice>)device;
    IOSurfaceRef surface = static_cast<IOSurfaceRef>(iosurface);
    if (mtl_device == nil || surface == nullptr) return;
    MTLTextureDescriptor* td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:static_cast<MTLPixelFormat>(desc.pixel_format)
                                     width:desc.width
                                    height:desc.height
                                 mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = static_cast<MTLTextureUsage>(desc.usage);
    id<MTLTexture> tex = [mtl_device newTextureWithDescriptor:td iosurface:surface plane:plane];
    if (tex == nil) return;
    m_desc.storage_mode = MTLStorageModeShared;
    m_desc.mip_levels = 1;
    m_desc.array_size = 1;
    m_desc.depth = 1;
    m_desc.texture_type = 2u;  // MTLTextureType2D
    CFRetain(surface);
    m_plane_surface = surface;
    m_texture = (__bridge_retained void*)tex;
}

std::unique_ptr<MetalBackendTexture2D> MetalBackendTexture2D::over_surface(
    void* device, void* command_queue, const BackendTexture2DDesc& desc, void* iosurface,
    std::shared_ptr<const void> keep_alive) {
    IOSurfaceRef surface = static_cast<IOSurfaceRef>(iosurface);
    if (surface == nullptr || device == nullptr) return refuse("no surface");
    const bool p010 = desc.pixel_format == PixelFormat::P010;
    if (desc.pixel_format != PixelFormat::NV12 && !p010) return refuse("not a planar video format");
    if (desc.mip_levels != 1 || desc.array_size != 1 || desc.sample_count > 1 || desc.cube || desc.shareable ||
        desc.shared_mirror || desc.cpu_writable || desc.render_target || desc.unordered_access ||
        desc.depth_stencil || desc.tiled || desc.residency_companion || desc.heap != nullptr ||
        desc.channel_swizzle != BackendTexture2DDesc::ChannelSwizzle::Identity)
        return refuse("shape or usage the zero-copy form cannot carry");
    if (desc.width == 0 || desc.height == 0 || desc.width % 2u != 0 || desc.height % 2u != 0)
        return refuse("odd or zero extent");
    if (IOSurfaceGetPlaneCount(surface) != 2) return refuse("plane count is not 2");
    const OSType f = IOSurfaceGetPixelFormat(surface);
    if (p010 ? (f != kx420 && f != kxf20) : (f != k420v && f != k420f)) return refuse("surface pixel format");
    const auto base = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(surface));
    const uintptr_t offset[2] = {
        reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(surface, 0)) - base,
        reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(surface, 1)) - base};
    const usize alloc = IOSurfaceGetAllocSize(surface);
    const usize row_bytes = usize{desc.width} * (p010 ? 2u : 1u);
    for (u32 p = 0; p < 2; ++p) {
        const usize rows = p ? desc.height / 2u : desc.height;
        const usize bpr = IOSurfaceGetBytesPerRowOfPlane(surface, p);
        const usize end = p == 0 ? offset[1] : alloc;
        if (bpr < row_bytes || offset[p] + bpr * (rows - 1) + row_bytes > end)
            return refuse("surface allocation smaller than the description");
    }

    TextureDesc luma{};
    u32 cube_faces = 1;
    if (describe(desc, luma, cube_faces) != nullptr) return refuse("description");
    luma.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    luma.storage_mode = MTLStorageModeShared;
    luma.render_target = false;
    luma.shareable = false;
    auto luma_tex = std::make_shared<MetalTexture>(device, iosurface, 0u, luma);
    if (luma_tex->handle() == nullptr) return refuse("Metal refused the luma plane");

    BackendTexture2DDesc chroma = desc;
    chroma.pixel_format = planar_chroma_format(desc.pixel_format);
    chroma.width = desc.width / 2u;
    chroma.height = desc.height / 2u;
    chroma.pixel_format_view = true;
    TextureDesc chroma_metal{};
    if (describe(chroma, chroma_metal, cube_faces) != nullptr) return refuse("chroma description");
    chroma_metal.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    chroma_metal.storage_mode = MTLStorageModeShared;
    chroma_metal.render_target = false;
    chroma_metal.shareable = false;
    auto chroma_tex = std::make_shared<MetalTexture>(device, iosurface, 1u, chroma_metal);
    if (chroma_tex->handle() == nullptr) return refuse("Metal refused the chroma plane");

    auto out = std::unique_ptr<MetalBackendTexture2D>(
        new MetalBackendTexture2D(device, command_queue, std::move(luma_tex), desc));
    out->m_plane1 = std::make_unique<MetalBackendTexture2D>(device, command_queue, std::move(chroma_tex), chroma);
    out->m_surface_id = IOSurfaceGetID(surface);
    out->m_surface_keep_alive = std::move(keep_alive);
    return out;
}

void MetalBackendTexture2D::retire_surface_keep_alive(std::shared_ptr<const void> keep_alive) {
    // Released by the completion handler of the command buffer that carries
    // everything recorded so far on the stream (MetalSubmitQueue::
    // record_encode: in stream order), so a queued write to the texture
    // lands before the host decoder may reuse the surface.
    auto& queue = MetalSubmitQueue::instance();
    if (MetalSubmitQueue::thread_capturing()) {
        // A command list is being recorded on this thread: its work runs when
        // executed, later; wait for the stream instead (rare: a texture
        // destroyed while capturing).
        queue.drain_for_readback();
        return;
    }
    auto holder = std::make_shared<std::shared_ptr<const void>>(std::move(keep_alive));
    queue.record_encode([holder](void* command_buffer) {
        id<MTLCommandBuffer> cmd = (__bridge id<MTLCommandBuffer>)command_buffer;
        std::shared_ptr<std::shared_ptr<const void>> h = holder;
        [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
          h->reset();
        }];
    });
    // Hand the recording over now (a flush, not a wait): until it is
    // submitted the owner -- and with it a decoder's surface -- would stay
    // out of its pool however long the stream records nothing else.
    (void)queue.submit();
}

std::unique_ptr<BackendTexture2D> MetalDevice::create_texture_2d_over_surface(
    const BackendTexture2DDesc& desc, void* native_surface, std::shared_ptr<const void> keep_alive) {
    auto t = MetalBackendTexture2D::over_surface(m_device, m_command_queue, desc, native_surface,
                                                 std::move(keep_alive));
    if (!t || !t->valid()) return nullptr;
    return t;
}

}  // namespace vitreo::graphics
