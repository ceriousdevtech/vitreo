/// @file metal_texture.mm
/// @brief Metal GPU texture implementation

#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include "graphics/metal/metal_texture.hpp"
#include "graphics/contracts/backend_memory.hpp"
#include "graphics/metal/metal_tiled.hpp"
#include "graphics/contracts/format_converter.hpp"
#include "graphics/metal/metal_backend_enums.hpp"
#include "core/base/profile_switches.hpp"

#include <array>
#include <mutex>
#include <set>
#include <tuple>
#include <unordered_map>

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace vitreo::graphics {
namespace {

/// Metal aborts the process from -[MTLTextureDescriptor validateWithDevice:]
/// when a descriptor names a pixel format the device does not implement, so an
/// unmappable guest format must be rejected before it reaches Metal. Vitreo's
/// contract is to fail the guest's creation call, not to die.
///
/// 0 is the converters' "no Metal equivalent" result. 255
/// (Depth24Unorm_Stencil8) is unimplemented on every Apple-family GPU; the
/// format converters resolve 24-bit depth to Depth32Float_Stencil8 instead,
/// and this guard catches any path that still asks for it.
bool metal_pixel_format_supported(id<MTLDevice> device, u32 pixel_format) {
    if (pixel_format == 0) return false;
    if (pixel_format == 255 /* Depth24Unorm_Stencil8 */ &&
        (device == nil || !device.depth24Stencil8PixelFormatSupported)) {
        return false;
    }
    return true;
}

/// The IOSurface value a shared texture's SharedTextureRecord lives under.
CFStringRef shared_record_key() { return CFSTR("VitreoSharedTexture"); }

/// CoreVideo pixel-format code whose documented layout (CVPixelBuffer.h) is
/// exactly this Metal format's, or 0. The code is descriptive only -- every
/// Vitreo opener reads the SharedTextureRecord -- so a format without an
/// exact CoreVideo twin carries none rather than a near miss: 'l10r' is
/// ARGB2101010 with R in bits 20-29, the reverse of RGB10A2Unorm.
u32 core_video_code(MTLPixelFormat format) {
    switch (format) {
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB: return 0x42475241u;   // 'BGRA'
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB: return 0x52474241u;   // 'RGBA'
    case MTLPixelFormatRGBA16Float: return 0x52476841u;       // 'RGhA'
    case MTLPixelFormatRGBA32Float: return 0x52476641u;       // 'RGfA'
    case MTLPixelFormatRGBA16Unorm: return 0x6c363472u;       // 'l64r'
    case MTLPixelFormatR8Unorm: return 0x4c303038u;           // 'L008'
    case MTLPixelFormatRG8Unorm: return 0x32433038u;          // '2C08'
    case MTLPixelFormatR16Unorm: return 0x4c303136u;          // 'L016'
    case MTLPixelFormatRG16Unorm: return 0x32433136u;         // '2C16'
    case MTLPixelFormatR16Float: return 0x4c303068u;          // 'L00h'
    case MTLPixelFormatRG16Float: return 0x32433068u;         // '2C0h'
    case MTLPixelFormatR32Float: return 0x4c303066u;          // 'L00f'
    case MTLPixelFormatRG32Float: return 0x32433066u;         // '2C0f'
    default: return 0u;
    }
}

} // namespace

u32 iosurface_bytes_per_element(u32 mtl_pixel_format) noexcept {
    // Ordinary uncompressed colour formats: Metal backs these with an
    // IOSurface whose element size is the texel size. Compressed, depth and
    // stencil formats have no IOSurface form, and the packed 16-bit /
    // shared-exponent ones are left out (not IOSurface-renderable on every
    // Mac GPU).
    switch (static_cast<MTLPixelFormat>(mtl_pixel_format)) {
    case MTLPixelFormatA8Unorm:
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatR8Snorm:
    case MTLPixelFormatR8Uint:
    case MTLPixelFormatR8Sint:
        return 1;
    case MTLPixelFormatR16Unorm:
    case MTLPixelFormatR16Snorm:
    case MTLPixelFormatR16Uint:
    case MTLPixelFormatR16Sint:
    case MTLPixelFormatR16Float:
    case MTLPixelFormatRG8Unorm:
    case MTLPixelFormatRG8Snorm:
    case MTLPixelFormatRG8Uint:
    case MTLPixelFormatRG8Sint:
        return 2;
    case MTLPixelFormatR32Uint:
    case MTLPixelFormatR32Sint:
    case MTLPixelFormatR32Float:
    case MTLPixelFormatRG16Unorm:
    case MTLPixelFormatRG16Snorm:
    case MTLPixelFormatRG16Uint:
    case MTLPixelFormatRG16Sint:
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatRGBA8Snorm:
    case MTLPixelFormatRGBA8Uint:
    case MTLPixelFormatRGBA8Sint:
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatRGB10A2Uint:
    case MTLPixelFormatRG11B10Float:
        return 4;
    case MTLPixelFormatRG32Uint:
    case MTLPixelFormatRG32Sint:
    case MTLPixelFormatRG32Float:
    case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatRGBA16Snorm:
    case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatRGBA16Sint:
    case MTLPixelFormatRGBA16Float:
        return 8;
    case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGBA32Sint:
    case MTLPixelFormatRGBA32Float:
        return 16;
    default:
        return 0;
    }
}

bool texture_is_lossless(void* handle) {
    id<MTLTexture> texture = (__bridge id<MTLTexture>)handle;
    if (texture == nil || texture.storageMode != MTLStorageModePrivate ||
        !texture.allowGPUOptimizedContents || texture.width < 16 ||
        texture.height < 16) {
        return false;
    }
    switch (texture.pixelFormat) {
    case MTLPixelFormatDepth16Unorm:
    case MTLPixelFormatDepth32Float:
    case MTLPixelFormatDepth32Float_Stencil8:
    case MTLPixelFormatStencil8:
        return true;
    default:
        return (texture.usage & (MTLTextureUsagePixelFormatView |
                                 MTLTextureUsageShaderWrite)) == 0;
    }
}

namespace {

/// VITREO_PRESENT_RATE: one line per kind of render-target or depth texture
/// of at least 512x512, saying whether it keeps lossless compression
/// (texture_is_lossless) and what may cost it that: PixelFormatView (a
/// typeless or UAV resource), ShaderWrite (a UAV), plain contents. The GPU
/// cost of a frame's passes follows it.
void note_render_texture(id<MTLTexture> texture, bool placed) {
    static const bool on = switches::profile::present_rate.enabled();
    if (!on || texture == nil) return;
    const MTLTextureUsage usage = texture.usage;
    if ((usage & MTLTextureUsageRenderTarget) == 0 ||
        texture.width * texture.height < 512u * 512u) {
        return;
    }
    const bool optimized = texture.allowGPUOptimizedContents &&
                           texture.storageMode == MTLStorageModePrivate;
    const bool pfv = (usage & MTLTextureUsagePixelFormatView) != 0;
    const bool write = (usage & MTLTextureUsageShaderWrite) != 0;
    using Key = std::tuple<unsigned long, unsigned long, unsigned long, unsigned long,
                           unsigned long, bool, bool>;
    static std::mutex mu;
    static std::set<Key> seen;
    {
        std::lock_guard<std::mutex> lock(mu);
        if (seen.size() > 512 ||
            !seen.insert(Key{texture.pixelFormat, texture.width, texture.height,
                             usage, texture.sampleCount, placed, optimized})
                 .second) {
            return;
        }
    }
    std::fprintf(stderr,
                 "[metal-rt] %lux%lu fmt=%lu samples=%lu mips=%lu %s usage=0x%lx "
                 "compressible=%d%s%s%s\n",
                 static_cast<unsigned long>(texture.width),
                 static_cast<unsigned long>(texture.height),
                 static_cast<unsigned long>(texture.pixelFormat),
                 static_cast<unsigned long>(texture.sampleCount),
                 static_cast<unsigned long>(texture.mipmapLevelCount),
                 placed ? "placed" : "committed",
                 static_cast<unsigned long>(usage),
                 texture_is_lossless((__bridge void*)texture) ? 1 : 0,
                 pfv ? " pfv" : "",
                 write ? " shader-write" : "", optimized ? "" : " plain");
}

}  // namespace

/// The Metal descriptor for @p desc, or nil when it cannot be expressed.
/// Shared by texture creation and by the placement-heap size query
/// (placement_size_and_align), so a texture placed in a heap is exactly the one its
/// size and alignment were computed for.
static MTLTextureDescriptor* texture_descriptor_for(const TextureDesc& desc) {
    MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
    td.textureType      = static_cast<MTLTextureType>(desc.texture_type);
    td.pixelFormat       = static_cast<MTLPixelFormat>(desc.pixel_format);
    td.width             = desc.width;
    td.height            = desc.height;
    td.depth             = desc.depth;
    td.mipmapLevelCount  = desc.mip_levels;
    td.arrayLength       = desc.array_size;
    td.sampleCount       = desc.sample_count > 1 ? desc.sample_count : 1;
    if (desc.sample_count > 1) {
        td.textureType = desc.array_size > 1
            ? MTLTextureType2DMultisampleArray
            : MTLTextureType2DMultisample;
        td.mipmapLevelCount = 1;
        td.arrayLength = desc.array_size;
    }
    td.storageMode       = static_cast<MTLStorageMode>(desc.storage_mode);

    MTLTextureUsage mtl_usage = static_cast<MTLTextureUsage>(desc.usage);
    if (desc.render_target) {
        mtl_usage |= MTLTextureUsageRenderTarget;
    }
    // Learn D3D11_TEX2D_SRV: an SRV may expose a mip window smaller than
    // the resource. A view of the texture's own format (or its sRGB twin)
    // with other levels, slices, type or swizzle needs no PixelFormatView,
    // which would turn lossless compression off; the caller asks for it
    // (usage) only when a view may reinterpret the format.
    td.usage = metal_atomic_usage(td.pixelFormat, mtl_usage);
    if (desc.placement_sparse) {
        if (@available(macOS 26.0, *)) {
            td.placementSparsePageSize = MTLSparsePageSize64;
            td.storageMode = MTLStorageModePrivate;
            // Lossless compression keeps per-texture metadata outside the
            // mapped pages, so another tiled resource sharing those pages
            // would read the compressed bytes as texels (measured: a render
            // pass on the reading texture scrambles an alias's data, 256 of
            // 65536 texels right). D3D resources sharing tiles see the same
            // data when compatible (Learn, "Tile access limitations with
            // duplicate mappings"), so tiled textures keep plain storage.
            td.allowGPUOptimizedContents = NO;
        } else {
            return nil;
        }
    }

    // D3D9 L8/A8L8 sample as luminance RGB (Learn: undefined channels → 1).
    // Metal R8/RG8 otherwise return (R,0,0,1)/(R,G,0,1). Metal rejects a
    // swizzled texture that is also a render target (descriptor validation
    // aborts the process), so a luminance render target is stored plain and
    // sampled through swizzled views (MetalBackendTexture2D::
    // native_shader_handle), which need PixelFormatView.
    if (desc.channel_swizzle != 0u && desc.render_target) {
        td.usage = td.usage | MTLTextureUsagePixelFormatView;
    } else if (desc.channel_swizzle == 1u) {
        td.swizzle = MTLTextureSwizzleChannelsMake(
            MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed,
            MTLTextureSwizzleOne);
    } else if (desc.channel_swizzle == 2u) {
        td.swizzle = MTLTextureSwizzleChannelsMake(
            MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed,
            MTLTextureSwizzleGreen);
    }
    if (desc.heap_placed) {
        // A texture placed in a D3D12 heap (CreatePlacedResource) takes the
        // heap's storage and hazard tracking.
        td.storageMode = MTLStorageModePrivate;
        td.hazardTrackingMode = MTLHazardTrackingModeTracked;
        if (desc.placement_heap != nullptr) {
            id<MTLHeap> heap = (__bridge id<MTLHeap>)desc.placement_heap;
            td.storageMode = heap.storageMode;
            td.cpuCacheMode = heap.cpuCacheMode;
            td.hazardTrackingMode = heap.hazardTrackingMode;
        }
        // In a GPU-private heap it keeps lossless compression, as a
        // committed texture does. D3D12 aliasing allows it (Learn, "Memory
        // aliasing and data inheritance"): once another resource on the same
        // memory is used, this one's contents are undefined ("Reads of
        // invalidated resources result in undefined resource contents"), and
        // a render target or depth stencil must first be cleared, discarded
        // or fully copied; both rewrite every tile's data and metadata.
        // Inheritance is defined only between textures whose "entire
        // resource description must be identical" at the same offset (ROW_
        // MAJOR, standard-swizzle and cross-adapter textures, the other
        // cases, are refused at creation): an identical Metal descriptor at
        // the same placement offset has the same layout, metadata included,
        // because a placement texture lives entirely inside the size and
        // alignment heapTextureSizeAndAlign gave it. A CPU-visible heap keeps
        // plain contents for Map / WriteToSubresource.
        // Uncompressed placed render targets doubled the bandwidth of every
        // UE transient (RDG) target against D3D11's committed textures.
        if (td.storageMode != MTLStorageModePrivate) {
            td.allowGPUOptimizedContents = NO;
        }
    }
    return td;
}

/// The answers placement_size_and_align has had. Each is a constant of the
/// device and the description, and asking builds a descriptor object and goes
/// through the driver, twice for each vkCreateImage. A program that
/// streams textures creates hundreds of a few dozen shapes in one go, with
/// its frame waiting.
class PlacementCache {
public:
    using Key = std::array<u64, 9>;
    static Key key_of(void* device, const TextureDesc& d, BackendHeapStorage storage) {
        const auto two = [](u32 a, u32 b) { return u64{a} << 32 | b; };
        return {reinterpret_cast<uintptr_t>(device), two(d.width, d.height),
                two(d.depth, d.mip_levels), two(d.array_size, d.pixel_format),
                two(d.texture_type, d.usage), two(d.storage_mode, d.sample_count),
                two(d.channel_swizzle, static_cast<u32>(storage)),
                two(d.render_target, d.shareable), d.placement_sparse};
    }
    /// False when @p key was never asked. A size of 0: Metal cannot place it.
    bool find(const Key& key, MTLSizeAndAlign& out) {
        std::lock_guard<std::mutex> lock(m_mu);
        const auto it = m_known.find(key);
        if (it == m_known.end()) return false;
        out = it->second;
        return true;
    }
    void add(const Key& key, MTLSizeAndAlign placement) {
        std::lock_guard<std::mutex> lock(m_mu);
        // Far more shapes than a program uses; start over rather than grow.
        if (m_known.size() >= 16384) m_known.clear();
        m_known[key] = placement;
    }

private:
    struct Hash {
        usize operator()(const Key& key) const noexcept {
            u64 h = 0;
            for (const u64 v : key) h = (h ^ v) * 0x9E3779B97F4A7C15ull, h ^= h >> 32;
            return static_cast<usize>(h);
        }
    };
    std::mutex m_mu;
    std::unordered_map<Key, MTLSizeAndAlign, Hash> m_known;
};

bool MetalTexture::placement_size_and_align(void* device,
                                            const TextureDesc& desc,
                                            u64& size, u64& alignment,
                                            BackendHeapStorage storage) {
    id<MTLDevice> mtl_device = (__bridge id<MTLDevice>)device;
    if (mtl_device == nil || !desc.heap_placed ||
        !metal_pixel_format_supported(mtl_device, desc.pixel_format)) {
        return false;
    }
    static PlacementCache cache;
    const PlacementCache::Key key = PlacementCache::key_of(device, desc, storage);
    MTLSizeAndAlign placement{};
    if (cache.find(key, placement)) {
        if (placement.size == 0) return false;
        size = placement.size;
        alignment = placement.align;
        return true;
    }
    MTLTextureDescriptor* td = texture_descriptor_for(desc);
    if (td == nil) return false;
    if (storage != BackendHeapStorage::Private) {
        td.storageMode = MTLStorageModeShared;
        td.cpuCacheMode = storage == BackendHeapStorage::SharedWriteCombined
                              ? MTLCPUCacheModeWriteCombined
                              : MTLCPUCacheModeDefaultCache;
        // What texture_descriptor_for gives a texture in such a heap.
        td.allowGPUOptimizedContents = NO;
    }
    placement = [mtl_device heapTextureSizeAndAlignWithDescriptor:td];
    cache.add(key, placement);
    if (placement.size == 0) return false;
    size = placement.size;
    alignment = placement.align;
    return true;
}

MetalTexture::MetalTexture(void* device, const TextureDesc& desc,
                           const void* initial_data)
    : m_desc(desc)
{
    id<MTLDevice> mtl_device = (__bridge id<MTLDevice>)device;

    if (!metal_pixel_format_supported(mtl_device, desc.pixel_format)) {
        VITREO_TRACE("[texture] unsupported pixel format %u for %ux%u\n",
                     desc.pixel_format, desc.width, desc.height);
        return;
    }

    MTLTextureDescriptor* td = texture_descriptor_for(desc);
    if (td == nil) return;
    if (desc.placement_sparse) m_desc.storage_mode = MTLStorageModePrivate;
    if (desc.heap_placed) {
        if (desc.placement_heap == nullptr) return;
        id<MTLHeap> heap = (__bridge id<MTLHeap>)desc.placement_heap;
        m_desc.storage_mode = static_cast<u32>(heap.storageMode);
        id<MTLTexture> placed = [heap newTextureWithDescriptor:td
                                                        offset:desc.heap_offset];
        note_render_texture(placed, true);
        m_texture = (__bridge_retained void*)placed;
        return;
    }

    id<MTLTexture> tex = nil;
    // Learn D3D11_RESOURCE_MISC_SHARED: the flag says the resource *may* be
    // shared with another device, not that it must be. Vitreo backs a shared
    // resource with a global IOSurface so a peer host process can open it by
    // ID, and an IOSurface holds exactly one 2D image of an ordinary colour
    // format (iosurface_bytes_per_element). Every other shape still has to be
    // a working texture: failing creation turns an optional capability into a
    // fatal render-thread error. A D3D11 renderer tags ordinary render targets
    // D3D11_RESOURCE_MISC_SHARED and treats a failed CreateTexture2D as
    // unrecoverable. Such a texture is created here without an IOSurface and
    // shared through a canonical store (metal_shared_resource.hpp,
    // MetalBackendTexture2D).
    const u32 element_bytes = iosurface_bytes_per_element(desc.pixel_format);
    const bool iosurface_backed =
        desc.shareable && !desc.placement_sparse && desc.texture_type == 2u && desc.mip_levels == 1u &&
        desc.array_size == 1u && desc.depth == 1u && desc.sample_count <= 1u &&
        element_bytes != 0u;
    if (desc.shareable && !iosurface_backed) {
        VITREO_TRACE(
            "[texture] shareable %ux%u fmt=%u mips=%u array=%u type=%u has no "
            "IOSurface representation; shared through a store\n",
            desc.width, desc.height, desc.pixel_format, desc.mip_levels,
            desc.array_size, desc.texture_type);
    }
    if (iosurface_backed) {
        // Metal reads an IOSurface-backed texture linearly: its row pitch must
        // be a multiple of the device's linear-texture alignment for the
        // format (at least 16 bytes, which narrow surfaces such as the 1x1
        // synchronisation textures graphics clients share also need), and of
        // what IOSurface itself aligns rows to.
        usize align = std::max<usize>(
            16u, [mtl_device minimumLinearTextureAlignmentForPixelFormat:
                                 static_cast<MTLPixelFormat>(
                                     desc.pixel_format)]);
        usize bytes_per_row =
            (static_cast<usize>(desc.width) * element_bytes + align - 1u) /
            align * align;
        bytes_per_row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow,
                                               bytes_per_row);
        NSMutableDictionary* properties = [@{
            (__bridge NSString*)kIOSurfaceWidth : @(desc.width),
            (__bridge NSString*)kIOSurfaceHeight : @(desc.height),
            (__bridge NSString*)kIOSurfaceBytesPerElement : @(element_bytes),
            (__bridge NSString*)kIOSurfaceBytesPerRow : @(bytes_per_row),
            (__bridge NSString*)kIOSurfaceAllocSize :
                @(bytes_per_row * static_cast<usize>(desc.height)),
            // Backend shared handles are IOSurface IDs. Mark the surface
            // global so a peer Vitreo host process can resolve that ID and
            // create its own Metal texture view without copying pixels.
            (__bridge NSString*)kIOSurfaceIsGlobal : @YES,
        } mutableCopy];
        const u32 code = core_video_code(
            static_cast<MTLPixelFormat>(desc.pixel_format));
        if (code != 0u) {
            properties[(__bridge NSString*)kIOSurfacePixelFormat] = @(code);
        }
        IOSurfaceRef surface = IOSurfaceCreate(
            (__bridge CFDictionaryRef)properties);
        if (surface != nullptr) {
            // The record's Metal fields are the texture actually allocated;
            // the rest (backend and frontend descriptions) is the caller's.
            SharedTextureRecord record{};
            if (!desc.shared_record.empty()) {
                (void)SharedTextureRecord::decode(desc.shared_record.data(),
                                                  desc.shared_record.size(),
                                                  record);
            }
            record.mtl_pixel_format = desc.pixel_format;
            record.usage = static_cast<u32>(td.usage);
            const std::vector<u8> encoded = record.encode();
            CFDataRef record_data = CFDataCreate(
                kCFAllocatorDefault, encoded.data(),
                static_cast<CFIndex>(encoded.size()));
            if (record_data != nullptr) {
                IOSurfaceSetValue(surface, shared_record_key(), record_data);
                CFRelease(record_data);
                MTLStorageMode requested = td.storageMode;
                td.storageMode = MTLStorageModeShared;
                tex = [mtl_device newTextureWithDescriptor:td
                                                 iosurface:surface
                                                     plane:0];
                if (tex == nil) td.storageMode = requested;
            }
            if (tex != nil) {
                m_iosurface = surface;
                m_desc.storage_mode = MTLStorageModeShared;
                m_desc.shared_record = encoded;
            } else {
                CFRelease(surface);
            }
        }
        if (tex == nil) {
            // No IOSurface for it (e.g. beyond what IOSurface allocates):
            // still a working texture, reporting no shared handle.
            VITREO_TRACE("[texture] shareable %ux%u fmt=%u: IOSurface "
                         "allocation failed; created unshared\n",
                         desc.width, desc.height, desc.pixel_format);
        }
    }
    if (tex == nil) {
        m_desc.shared_record.clear();
        tex = [mtl_device newTextureWithDescriptor:td];
    }
    note_render_texture(tex, false);
    m_texture = (__bridge_retained void*)tex;

    VITREO_TRACE("[texture] created %ux%u fmt=%u\n",
                 desc.width, desc.height, desc.pixel_format);

    if (initial_data) {
        // Compute bytes-per-row: assume 4 bytes/pixel for common BGRA8.
        // Caller should use upload() directly for non-standard formats.
        usize bpr = static_cast<usize>(desc.width) * 4;
        upload(initial_data, bpr, 0, 0);
    }
}

MetalTexture::MetalTexture(void* device, u32 iosurface_id) {
    id<MTLDevice> mtl_device = (__bridge id<MTLDevice>)device;
    IOSurfaceRef surface = IOSurfaceLookup(iosurface_id);
    if (mtl_device == nil || surface == nullptr) {
        if (std::getenv("VITREO_D3D11_DIAG") != nullptr) {
            std::fprintf(stderr,
                         "[texture] open_shared IOSurfaceLookup id=%u "
                         "device=%p surface=%p\n",
                         iosurface_id, device, surface);
        }
        if (surface != nullptr) CFRelease(surface);
        return;
    }
    const u32 width = static_cast<u32>(IOSurfaceGetWidth(surface));
    const u32 height = static_cast<u32>(IOSurfaceGetHeight(surface));
    // The creator's record names the Metal texture to recreate. A surface
    // without one (not a Vitreo shared texture) opens only as the 32-bit
    // BGRA form the IOSurface says it is.
    SharedTextureRecord record{};
    bool has_record = false;
    if (CFTypeRef value = IOSurfaceCopyValue(surface, shared_record_key())) {
        if (CFGetTypeID(value) == CFDataGetTypeID()) {
            CFDataRef data = static_cast<CFDataRef>(value);
            has_record = SharedTextureRecord::decode(
                CFDataGetBytePtr(data),
                static_cast<usize>(CFDataGetLength(data)), record);
        }
        CFRelease(value);
    }
    if (!has_record) {
        record = {};
        record.mtl_pixel_format = MTLPixelFormatBGRA8Unorm;
        record.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    }
    const u32 element_bytes =
        iosurface_bytes_per_element(record.mtl_pixel_format);
    const bool legacy_ok =
        has_record || IOSurfaceGetPixelFormat(surface) == 0x42475241u;
    if (width == 0 || height == 0 || !legacy_ok || element_bytes == 0 ||
        IOSurfaceGetBytesPerElement(surface) != element_bytes ||
        IOSurfaceGetPlaneCount(surface) > 1) {
        if (std::getenv("VITREO_D3D11_DIAG") != nullptr) {
            std::fprintf(stderr,
                         "[texture] open_shared reject id=%u %ux%u fmt=0x%x "
                         "record=%d mtl=%u\n",
                         iosurface_id, width, height,
                         static_cast<unsigned>(IOSurfaceGetPixelFormat(surface)),
                         has_record ? 1 : 0, record.mtl_pixel_format);
        }
        CFRelease(surface);
        return;
    }

    MTLTextureDescriptor* td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:static_cast<MTLPixelFormat>(
                                               record.mtl_pixel_format)
                                     width:width
                                    height:height
                                 mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = static_cast<MTLTextureUsage>(record.usage);
    id<MTLTexture> tex = [mtl_device newTextureWithDescriptor:td
                                         iosurface:surface
                                             plane:0];
    if (tex == nil) {
        CFRelease(surface);
        return;
    }
    m_desc.width = width;
    m_desc.height = height;
    m_desc.pixel_format = record.mtl_pixel_format;
    m_desc.texture_type = 2u;
    m_desc.mip_levels = 1u;
    m_desc.array_size = 1u;
    m_desc.storage_mode = MTLStorageModeShared;
    m_desc.usage = record.usage;
    m_desc.render_target = (record.usage & MTLTextureUsageRenderTarget) != 0;
    m_desc.shareable = true;
    if (has_record) m_desc.shared_record = record.encode();
    m_iosurface = surface;
    m_texture = (__bridge_retained void*)tex;
}

MetalTexture::MetalTexture(void* device, void* buffer, usize offset,
                           usize bytes_per_row, const TextureDesc& desc)
    : m_desc(desc)
{
    (void)device;  // the texture inherits the buffer's device
    id<MTLBuffer> mtl_buffer = (__bridge id<MTLBuffer>)buffer;
    if (mtl_buffer == nil) return;

    // Metal only backs 2D, single-mip, non-array textures with a buffer.
    // Silently producing a texture with its own storage instead would break
    // the aliasing the caller is relying on, so refuse and report null.
    if (desc.mip_levels != 1 || desc.array_size != 1 || desc.depth != 1) {
        VITREO_TRACE("[texture] buffer-backed requires 2D/1 mip/1 slice "
                     "(mips=%u slices=%u depth=%u)\n",
                     desc.mip_levels, desc.array_size, desc.depth);
        return;
    }
    if (bytes_per_row == 0 || offset + bytes_per_row * desc.height > [mtl_buffer length]) {
        VITREO_TRACE("[texture] buffer-backed range exceeds buffer: "
                     "offset=%zu bpr=%zu height=%u len=%zu\n",
                     offset, bytes_per_row, desc.height,
                     static_cast<usize>([mtl_buffer length]));
        return;
    }

    if (!metal_pixel_format_supported([mtl_buffer device], desc.pixel_format)) {
        VITREO_TRACE("[texture] buffer-backed unsupported pixel format %u\n",
                     desc.pixel_format);
        return;
    }

    MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
    td.textureType      = MTLTextureType2D;
    td.pixelFormat      = static_cast<MTLPixelFormat>(desc.pixel_format);
    td.width            = desc.width;
    td.height           = desc.height;
    td.depth            = 1;
    td.mipmapLevelCount = 1;
    td.arrayLength      = 1;
    // A buffer-backed texture must share the buffer's storage mode; the
    // allocations these alias are created shared so the CPU can write them.
    td.storageMode      = MTLStorageModeShared;

    MTLTextureUsage mtl_usage = static_cast<MTLTextureUsage>(desc.usage);
    if (desc.render_target) mtl_usage |= MTLTextureUsageRenderTarget;
    td.usage = metal_atomic_usage(td.pixelFormat, mtl_usage);

    id<MTLTexture> tex = [mtl_buffer newTextureWithDescriptor:td
                                                       offset:offset
                                                  bytesPerRow:bytes_per_row];
    m_texture = (__bridge_retained void*)tex;

    VITREO_TRACE("[texture] buffer-backed %ux%u fmt=%u offset=%zu bpr=%zu -> %s\n",
                 desc.width, desc.height, desc.pixel_format, offset, bytes_per_row,
                 tex ? "ok" : "FAILED");
}

MetalTexture::~MetalTexture() {
    if (m_texture && m_desc.placement_sparse) {
        MetalTiled::instance().forget(m_texture);
    }
    if (m_texture) {
        CFRelease(m_texture);
        m_texture = nullptr;
    }
    if (m_iosurface) {
        CFRelease(static_cast<IOSurfaceRef>(m_iosurface));
        m_iosurface = nullptr;
    }
    if (m_plane_surface) {
        CFRelease(static_cast<IOSurfaceRef>(m_plane_surface));
        m_plane_surface = nullptr;
    }
}

MetalTexture::NativeStorage MetalTexture::native_storage() const {
    NativeStorage storage = m_native_storage.load(std::memory_order_relaxed);
    if (storage != NativeStorage::Unknown) return storage;
    storage = NativeStorage::Other;
    @autoreleasepool {
        const id<MTLTexture> native = (__bridge id<MTLTexture>)m_texture;
        if (native != nil && [native respondsToSelector:@selector(isSparse)] && !native.isSparse &&
            native.storageMode == MTLStorageModePrivate && native.buffer == nil && native.iosurface == nullptr) {
            const id<MTLHeap> heap = native.heap;
            if (heap == nil) storage = NativeStorage::Own;
            else if (heap.type == MTLHeapTypePlacement) storage = NativeStorage::Placed;
        }
    }
    m_native_storage.store(storage, std::memory_order_relaxed);
    return storage;
}

u32 MetalTexture::shared_handle() const {
    return m_iosurface != nullptr
        ? IOSurfaceGetID(static_cast<IOSurfaceRef>(m_iosurface))
        : 0u;
}

void MetalTexture::upload(const void* data, usize bytes_per_row,
                          u32 mip, u32 slice) {
    u32 h = m_desc.height >> mip;
    if (h == 0) h = 1;
    upload_rows(data, bytes_per_row, mip, slice, 0, h);
}

void MetalTexture::upload_rows(const void* data, usize bytes_per_row,
                               u32 mip, u32 slice, u32 row_y, u32 row_height) {
    id<MTLTexture> tex = (__bridge id<MTLTexture>)m_texture;
    if (tex == nil || data == nullptr || bytes_per_row == 0 || row_height == 0) {
        return;
    }

    u32 w = m_desc.width >> mip;
    u32 h = m_desc.height >> mip;
    if (w == 0) w = 1;
    if (h == 0) h = 1;
    if (row_y >= h) return;
    if (row_y + row_height > h) {
        row_height = h - row_y;
    }

    // Compressed BC uploads are full-level only (block-row alignment).
    const u32 block_bytes = compressed_block_bytes_mtl(m_desc.pixel_format);
    if (block_bytes != 0) {
        if (row_y != 0 || row_height != h) return;
        MTLRegion region = MTLRegionMake2D(0, 0, w, h);
        const usize row_count = static_cast<usize>(
            (h + compressed_block_extent_mtl(m_desc.pixel_format).height - 1u) /
            compressed_block_extent_mtl(m_desc.pixel_format).height);
        const usize bytes_per_image = bytes_per_row * row_count;
        [tex replaceRegion:region
               mipmapLevel:mip
                     slice:slice
                 withBytes:data
               bytesPerRow:bytes_per_row
             bytesPerImage:bytes_per_image];
        return;
    }

    MTLRegion region = MTLRegionMake2D(0, row_y, w, row_height);
    const usize bytes_per_image = bytes_per_row * row_height;
    [tex replaceRegion:region
           mipmapLevel:mip
                 slice:slice
             withBytes:data
           bytesPerRow:bytes_per_row
           bytesPerImage:bytes_per_image];
}

bool MetalTexture::host_copy(bool write, void* data, usize bytes_per_row, u32 mip,
                             u32 slice, u32 x, u32 y, u32 z, u32 width, u32 height) {
    id<MTLTexture> tex = (__bridge id<MTLTexture>)m_texture;
    if (tex == nil || data == nullptr || width == 0 || height == 0 ||
        tex.storageMode != MTLStorageModeShared || tex.sampleCount > 1 ||
        mip >= tex.mipmapLevelCount) {
        return false;
    }
    switch (tex.pixelFormat) {
    case MTLPixelFormatDepth16Unorm:
    case MTLPixelFormatDepth32Float:
    case MTLPixelFormatStencil8:
    case MTLPixelFormatDepth32Float_Stencil8: return false;
    default: break;
    }
    const u32 level_width = std::max(1u, m_desc.width >> mip);
    const u32 level_height = std::max(1u, m_desc.height >> mip);
    if (x >= level_width || y >= level_height || width > level_width - x ||
        height > level_height - y) {
        return false;
    }
    const u32 block_height =
        std::max(1u, compressed_block_bytes_mtl(m_desc.pixel_format) != 0
                         ? compressed_block_extent_mtl(m_desc.pixel_format).height : 1u);
    const usize bytes_per_image = bytes_per_row * ((height + block_height - 1u) / block_height);
    const MTLRegion region = MTLRegionMake3D(x, y, z, width, height, 1);
    if (write) {
        [tex replaceRegion:region mipmapLevel:mip slice:slice withBytes:data
               bytesPerRow:bytes_per_row bytesPerImage:bytes_per_image];
    } else {
        [tex getBytes:data bytesPerRow:bytes_per_row bytesPerImage:bytes_per_image
           fromRegion:region mipmapLevel:mip slice:slice];
    }
    return true;
}

void MetalTexture::upload_region(const void* data, usize bytes_per_row,
                                 u32 mip, u32 slice, u32 x, u32 y,
                                 u32 width, u32 height) {
    id<MTLTexture> tex = (__bridge id<MTLTexture>)m_texture;
    if (tex == nil || data == nullptr || bytes_per_row == 0 ||
        width == 0 || height == 0) {
        return;
    }
    const u32 level_width = std::max(1u, m_desc.width >> mip);
    const u32 level_height = std::max(1u, m_desc.height >> mip);
    if (x >= level_width || y >= level_height ||
        width > level_width - x || height > level_height - y ||
        compressed_block_bytes_mtl(m_desc.pixel_format) != 0) {
        return;
    }
    const MTLRegion region = MTLRegionMake2D(x, y, width, height);
    [tex replaceRegion:region
           mipmapLevel:mip
                 slice:slice
             withBytes:data
           bytesPerRow:bytes_per_row
         bytesPerImage:bytes_per_row * height];
}

void MetalTexture::upload_volume(const void* data, usize bytes_per_row,
                                 usize bytes_per_image, u32 mip) {
    id<MTLTexture> tex = (__bridge id<MTLTexture>)m_texture;
    if (tex == nil || data == nullptr || bytes_per_row == 0 ||
        bytes_per_image == 0) {
        return;
    }
    if (m_desc.texture_type != 7u /* MTLTextureType3D */) return;

    u32 w = m_desc.width >> mip;
    u32 h = m_desc.height >> mip;
    u32 d = m_desc.depth >> mip;
    if (w == 0) w = 1;
    if (h == 0) h = 1;
    if (d == 0) d = 1;

    // Compressed volume mips are full-level only.
    const u32 block_bytes = compressed_block_bytes_mtl(m_desc.pixel_format);
    if (block_bytes != 0) {
        const usize row_count = static_cast<usize>(
            (h + compressed_block_extent_mtl(m_desc.pixel_format).height - 1u) /
            compressed_block_extent_mtl(m_desc.pixel_format).height);
        if (bytes_per_image < bytes_per_row * row_count) return;
    } else if (bytes_per_image < bytes_per_row * h) {
        return;
    }

    MTLRegion region = MTLRegionMake3D(0, 0, 0, w, h, d);
    [tex replaceRegion:region
           mipmapLevel:mip
                 slice:0
             withBytes:data
           bytesPerRow:bytes_per_row
         bytesPerImage:bytes_per_image];
}

} // namespace vitreo::graphics
