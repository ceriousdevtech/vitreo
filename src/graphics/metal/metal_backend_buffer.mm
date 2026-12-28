// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_backend_buffer.mm
/// @brief D3D12 heaps and the buffer-side MetalDevice members

#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/CAMetalLayer.h>
#include "metal_device.hpp"
#include "graphics/metal/metal_internal_pipeline.hpp"
#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/common/diagnostic_path.hpp"
#include "graphics/metal/metal_buffer.hpp"
#include "graphics/metal/metal_swapchain.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_residency.hpp"
#include "graphics/metal/metal_tiled.hpp"
#include "graphics/metal/metal_gpu_profile.hpp"
#include "graphics/contracts/delta_record.hpp"
#include "graphics/contracts/slim_record.hpp"
#include <vitreo/ab_cycle.hpp>

#include <atomic>
#include <cmath>
#include <chrono>
#include "graphics/metal/metal_texture.hpp"
#include "graphics/metal/metal_shared_resource.hpp"
#include "core/memory/host_memory_floor.hpp"

#include <mach/mach.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <limits>
#include <memory>
#include <map>
#include <unordered_map>
#include <utility>
#include <mutex>
#include <thread>
#include <deque>
#include <unistd.h>
#include <condition_variable>
#include <vector>

#include "graphics/metal/metal_backend_buffer.hpp"

using namespace vitreo;

namespace vitreo::graphics {

namespace {

bool record_byte_copy(id<MTLDevice> device, void* src, u64 src_offset,
                      void* dst, u64 dst_offset, u64 bytes) {
    static std::once_flag compile;
    static id<MTLComputePipelineState> pipeline;
    std::call_once(compile, [&] {
        NSError* error = nil;
        static constexpr auto source_code = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct Copy { ulong source; ulong destination; ulong bytes; ulong stride; };
kernel void copy_bytes(constant Copy& args [[buffer(0)]],
                       const device uchar* source [[buffer(1)]],
                       device uchar* destination [[buffer(2)]],
                       uint index [[thread_position_in_grid]]) {
    for (ulong byte = index; byte < args.bytes; byte += args.stride)
        destination[args.destination + byte] = source[args.source + byte];
}
)MSL";
        id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:source_code]
                                                      options:nil error:&error];
        id<MTLFunction> function = [library newFunctionWithName:@"copy_bytes"];
        if (function) pipeline = new_internal_compute_pipeline(device, function, &error);
        if (!pipeline) {
            std::fprintf(stderr, "[metal] byte buffer copy compilation failed: %s\n",
                         error ? error.localizedDescription.UTF8String : "missing function");
        }
    });
    if (!pipeline) return false;

    CsCompute copy{};
    copy.pipeline = (__bridge void*)pipeline;
    copy.buffers[1] = src;
    copy.buffers[2] = dst;
    copy.tx = 64;
    copy.gx = static_cast<u32>(std::min<u64>(1 + (bytes - 1) / copy.tx, 65535));
    copy.gy = copy.gz = 1;
    const u64 args[] = {src_offset, dst_offset, bytes, u64{copy.gx} * copy.tx};
    copy.constants.resize(sizeof(args));
    std::memcpy(copy.constants.data(), args, sizeof(args));
    MetalSubmitQueue::instance().record_compute(std::move(copy));
    return true;
}

/// A texture-capable heap uses an MTLHeap of type placement, so textures and
/// the whole-heap buffer alias the same memory. Shared placement heaps expose
/// that buffer's contents to the guest. CPU-visible buffer-only heaps wrap
/// page-aligned host memory without copying it.
class MetalBackendHeap final : public BackendHeap {
public:
    MetalBackendHeap(void* device, void* command_queue,
                     const BackendHeapDesc& desc)
        : m_size(desc.size) {
        id<MTLDevice> mtl_device = (__bridge id<MTLDevice>)device;
        if (mtl_device == nil || desc.size == 0) return;
        BackendBufferDesc buffer_desc{};
        buffer_desc.byte_width = static_cast<usize>(desc.size);
        buffer_desc.shader_resource = true;
        buffer_desc.unordered_access = true;
        buffer_desc.vertex_buffer = true;
        buffer_desc.index_buffer = true;
        buffer_desc.constant_buffer = true;
        buffer_desc.cpu_writable = desc.cpu_visible;
        if (desc.cpu_visible && desc.external_host != nullptr) {
            // Memory the caller owns: wrapped as it is, no deallocator.
            // external_release runs from the deallocator, after the GPU.
            std::function<void()> release = desc.external_release;
            const u64 page = static_cast<u64>(vm_page_size);
            if ((reinterpret_cast<uintptr_t>(desc.external_host) % page) != 0 ||
                (desc.size % page) != 0) {
                return;
            }
            void (^deallocator)(void*, NSUInteger) = nil;
            if (release) {
                deallocator = ^(void*, NSUInteger) {
                    release();
                };
            }
            id<MTLBuffer> buffer = [mtl_device
                newBufferWithBytesNoCopy:desc.external_host
                                  length:static_cast<NSUInteger>(desc.size)
                                 options:MTLResourceStorageModeShared
                             deallocator:deallocator];
            if (buffer == nil) return;
            m_host = desc.external_host;
            m_buffer = std::make_unique<MetalBackendBuffer>(
                device, (__bridge void*)buffer, buffer_desc);
            if (!m_buffer->valid()) {
                m_buffer.reset();
                m_host = nullptr;
            }
            return;
        }
        if (desc.cpu_visible && desc.buffers_only) {
            // 64 KiB: a multiple of every host page size, and D3D12's own
            // placement alignment, so every placed window stays page-aligned.
            constexpr u64 kGranule = 64u * 1024u;
            const u64 bytes = (desc.size + kGranule - 1u) / kGranule * kGranule;
            vm_address_t address = 0;
            if (vm_allocate(mach_task_self(), &address,
                            static_cast<vm_size_t>(bytes),
                            VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
                return;
            }
            // The deallocator runs when the last MTLBuffer reference drops --
            // after any command buffer still reading it -- so the pages
            // outlive in-flight GPU work, as the GPU needs.
            id<MTLBuffer> buffer = [mtl_device
                newBufferWithBytesNoCopy:reinterpret_cast<void*>(address)
                                  length:static_cast<NSUInteger>(bytes)
                                 options:MTLResourceStorageModeShared |
                                         (desc.gpu_read_only
                                              ? MTLResourceHazardTrackingModeUntracked
                                              : MTLResourceHazardTrackingModeDefault)
                             deallocator:^(void* pointer, NSUInteger length) {
                                 (void)vm_deallocate(
                                     mach_task_self(),
                                     reinterpret_cast<vm_address_t>(pointer),
                                     static_cast<vm_size_t>(length));
                             }];
            if (buffer == nil) {
                (void)vm_deallocate(mach_task_self(), address,
                                    static_cast<vm_size_t>(bytes));
                return;
            }
            m_host = reinterpret_cast<void*>(address);
            m_buffer = std::make_unique<MetalBackendBuffer>(
                device, (__bridge void*)buffer, buffer_desc);
            if (!m_buffer->valid()) {
                m_buffer.reset();
                m_host = nullptr;
            }
            return;
        }
        const MTLStorageMode storage = desc.cpu_visible ? MTLStorageModeShared
                                                       : MTLStorageModePrivate;
        const MTLCPUCacheMode cache = desc.cpu_visible && desc.write_combined
            ? MTLCPUCacheModeWriteCombined
            : MTLCPUCacheModeDefaultCache;
        // An explicitly ordered heap (D3D12): every encoder that touches it
        // waits on the fences of the encoders before the frontend's last
        // barrier (MetalCommandRecorder::ordering_encoder_began), on the one
        // device queue, so Metal's own tracking of the whole-heap buffer only
        // adds dependencies between encoders D3D12 lets overlap. Within an
        // encoder Metal never tracked anyway. Only a buffers-only heap: a
        // texture placed in a heap takes the heap's mode whatever its
        // descriptor asks (measured, macOS 26), and a render target must stay
        // tracked -- D3D12 orders render-target and depth writes between
        // draws with no barrier, across the encoders a pass is split into.
        static const bool untracked_switch =
            switches::graphics_metal::metal_untracked_heaps.enabled();
        // A stage-ordered heap (Vulkan) is untracked whatever it holds: Metal
        // tracks a heap as one resource, so every pass using any image in it
        // waited for the one before, and no two stages ever overlapped.
        // MetalCommandRecorder::stage_barrier orders it, and chains the
        // fragment stages of successive render encoders, which is the order a
        // pass split across encoders needs.
        const bool stages = untracked_switch && desc.stage_ordering;
        const bool untracked = stages || (untracked_switch && desc.explicit_ordering &&
                                          desc.buffers_only);
        constexpr u32 kAllStages = GraphicsBackendDevice::kStagesAll;
        // From here on every encoder carries the fences later barriers name.
        if (stages) MetalSubmitQueue::instance().record_stage_barrier(kAllStages, kAllStages);
        const MTLResourceOptions options =
            (desc.cpu_visible ? MTLResourceStorageModeShared
                              : MTLResourceStorageModePrivate) |
            (cache == MTLCPUCacheModeWriteCombined
                 ? MTLResourceCPUCacheModeWriteCombined
                 : MTLResourceCPUCacheModeDefaultCache) |
            (untracked ? MTLResourceHazardTrackingModeUntracked
                       : MTLResourceHazardTrackingModeTracked);
        id<MTLHeap> heap = nil;
        id<MTLBuffer> buffer = nil;
        if (desc.buffers_only) {
            // Nothing will be placed but windows of the buffer itself.
            buffer = [mtl_device newBufferWithLength:desc.size options:options];
        } else {
            const MTLSizeAndAlign whole =
                [mtl_device heapBufferSizeAndAlignWithLength:desc.size
                                                     options:options];
            MTLHeapDescriptor* heap_desc = [[MTLHeapDescriptor alloc] init];
            heap_desc.type = MTLHeapTypePlacement;
            heap_desc.storageMode = storage;
            heap_desc.cpuCacheMode = cache;
            heap_desc.hazardTrackingMode = untracked
                                               ? MTLHazardTrackingModeUntracked
                                               : MTLHazardTrackingModeTracked;
            heap_desc.size = std::max<NSUInteger>(whole.size, desc.size);
            heap = [mtl_device newHeapWithDescriptor:heap_desc];
            if (heap == nil) return;
            buffer = [heap newBufferWithLength:desc.size
                                       options:options
                                        offset:0];
        }
        if (buffer == nil) return;
        // Windows zero-fills every new heap unless the application opts out
        // (D3D12_HEAP_FLAG_CREATE_NOT_ZEROED); Metal does not. Committed on
        // the queue now, like texture zero-initialisation, so it runs before
        // anything recorded against the heap afterwards.
        id<MTLCommandQueue> queue =
            (__bridge id<MTLCommandQueue>)command_queue;
        if (desc.cpu_visible) {
            m_host = buffer.contents;
            if (m_host == nullptr ||
                reinterpret_cast<uintptr_t>(m_host) % vm_page_size != 0) {
                m_host = nullptr;
                return;
            }
            std::memset(m_host, 0, static_cast<usize>(desc.size));
        } else if (untracked) {
            // Untracked: no command buffer committed apart would be waited
            // for, and waiting here cost ~85 us a committed buffer (UE frame
            // bench, streaming thread). Recorded on the submit stream
            // between two ordering barriers instead: the first turns fences
            // on (the fill's encoder then updates one, whatever ops other
            // threads append around it), the second makes every later
            // encoder wait for it.
            if (desc.caller_zero_fills) {
                m_owes_zero_fill = true;
                m_owed_stages = stages;
            } else {
                record_zero_fill((__bridge void*)buffer, stages);
            }
        } else if (queue != nil) {
            @autoreleasepool {
                id<MTLCommandBuffer> commands = [queue commandBuffer];
                id<MTLBlitCommandEncoder> blit =
                    [commands blitCommandEncoder];
                [blit fillBuffer:buffer
                           range:NSMakeRange(0, static_cast<NSUInteger>(
                                                    desc.size))
                           value:0];
                [blit endEncoding];
                MetalSubmitQueue::instance().commit_unordered((__bridge void*)commands);
            }
        }
        if (heap != nil) m_heap = (__bridge_retained void*)heap;
        m_buffer = std::make_unique<MetalBackendBuffer>(
            device, (__bridge void*)buffer, buffer_desc);
        if (!m_buffer->valid()) {
            m_buffer.reset();
            m_host = nullptr;
        }
    }

    ~MetalBackendHeap() override {
        if (m_resident != nullptr) {
            // Leaves the set once the work committed so far has completed.
            MetalResidency::instance().change(m_resident, nullptr);
            CFRelease(m_resident);
        }
        m_buffer.reset();
        if (m_heap != nullptr) CFRelease(m_heap);
    }

    /// BackendHeapDesc::always_resident.
    void make_resident() {
        if (m_resident != nullptr || !valid()) return;
        void* const buffer = m_buffer->native_handle();
        if (buffer == nullptr) return;
        m_resident = const_cast<void*>(CFRetain(buffer));
        MetalResidency::instance().change(nullptr, m_resident);
    }

    bool valid() const noexcept override { return m_buffer != nullptr; }
    u64 size() const noexcept override { return m_size; }
    void* host_pointer() const noexcept override { return m_host; }
    BackendBuffer* buffer() noexcept override { return m_buffer.get(); }
    void zero_fill() override {
        if (!m_owes_zero_fill || !valid()) return;
        m_owes_zero_fill = false;
        record_zero_fill(m_buffer->native_handle(), m_owed_stages);
    }
    /// The id<MTLHeap> textures are placed in; null for a buffer-only heap.
    [[nodiscard]] void* native_heap() const noexcept { return m_heap; }

private:
    /// Untracked: no command buffer committed apart would be waited for, so
    /// the fill is recorded on the submit stream between two barriers.
    void record_zero_fill(void* buffer, bool stages) const {
        // No fence of the guest orders the fill before the heap's first use.
        const MetalSubmitQueue::UnorderedScope unordered;
        auto& stream = MetalSubmitQueue::instance();
        const usize bytes = static_cast<usize>(m_size);
        if (stages) {
            stream.record_fill_buffer(buffer, 0, bytes, 0);
            stream.record_stage_barrier(GraphicsBackendDevice::kStagesAll,
                                        GraphicsBackendDevice::kStagesAll);
        } else {
            stream.record_ordering_barrier();
            stream.record_fill_buffer(buffer, 0, bytes, 0);
            stream.record_ordering_barrier();
        }
    }

    /// BackendHeapDesc::caller_zero_fills: zero_fill() is still to come.
    bool m_owes_zero_fill{false};
    bool m_owed_stages{false};
    u64 m_size{0};
    void* m_heap{nullptr};
    /// The retained buffer whose allocation the residency set holds for us.
    void* m_resident{nullptr};
    void* m_host{nullptr};
    std::unique_ptr<MetalBackendBuffer> m_buffer;
};

} // namespace

/// The id<MTLHeap> of a BackendHeap this device created (every one is a
/// MetalBackendHeap: no RTTI, the relationship is by construction).
[[nodiscard]] void* metal_heap_handle(const BackendHeap* heap) {
    return heap != nullptr
               ? static_cast<const MetalBackendHeap*>(heap)->native_heap()
               : nullptr;
}

void MetalBackendBuffer::note_gpu_write(usize offset, usize length) {
    if (m_buffer == nullptr) return;
    if (m_buffer->window_storage() && m_buffer->has_storage() &&
        m_buffer->storage_busy()) {
        void* const old_handle = m_buffer->handle();
        const usize old_offset = m_buffer->gpu_offset();
        // Read before the move: the new window starts with no pending write.
        const bool old_write_pending = m_buffer->gpu_write_pending();
        const usize width = m_desc.byte_width;
        const bool whole = offset == 0 && length != kUnknownRange &&
                           length >= width;
        BackendBufferWindow fresh{};
        // A true replace_window has already moved this buffer to `fresh`
        // (set_window); a false one changed nothing.
        if (m_source != nullptr && m_source->replace_window(*this, fresh)) {
            void* const new_handle =
                static_cast<MetalBackendBuffer*>(fresh.storage)
                    ->native_handle();
            if (!whole && old_write_pending) {
                // The old window's bytes are not final until that write
                // runs: carry them over on the GPU timeline, after it.
                MetalSubmitQueue::instance().record_copy_buffer(
                    old_handle, new_handle, width, old_offset, fresh.offset);
            } else if (!whole) {
                id<MTLBuffer> from = (__bridge id<MTLBuffer>)old_handle;
                id<MTLBuffer> to = (__bridge id<MTLBuffer>)new_handle;
                if (from != nil && to != nil && [from contents] != nullptr &&
                    [to contents] != nullptr) {
                    std::memcpy(static_cast<u8*>([to contents]) + fresh.offset,
                                static_cast<const u8*>([from contents]) +
                                    old_offset,
                                width);
                }
            }
        } else {
            // No fresh window: order the write after the current one's work.
            (void)m_buffer->wait_until_storage_idle();
        }
    }
    m_buffer->note_gpu_write();
}

bool MetalBackendBuffer::set_window(const BackendBufferWindow& window) {
    if (m_buffer == nullptr || !m_buffer->window_storage() ||
        window.storage == nullptr) {
        return false;
    }
    void* const handle =
        static_cast<MetalBackendBuffer*>(window.storage)->native_handle();
    return handle != nullptr &&
           m_buffer->retarget_window(handle, window.offset);
}

std::unique_ptr<BackendBuffer> MetalDevice::create_buffer(
    const BackendBufferDesc& desc, const void* initial_data) {
    if (desc.window) {
        // Its bytes are a heap's, counted when the heap was made; it has no
        // storage (valid() false) until its first set_window.
        if (!available() || desc.byte_width == 0 || initial_data != nullptr) {
            return nullptr;
        }
        return std::make_unique<MetalBackendBuffer>(m_device, desc, nullptr);
    }
    // A tiled buffer allocates nothing (its tile pools do).
    if (!desc.tiled &&
        !vitreo::memory::host_can_allocate_gpu(desc.byte_width,
                                               gpu_working_set(), "GPU buffer")) {
        return nullptr;
    }
    auto buffer = std::make_unique<MetalBackendBuffer>(
        m_device, desc, initial_data, desc.shader_resource || desc.unordered_access
            ? typed_buffer_offset_alignment() : 1);
    if (!buffer->valid()) return nullptr;
    return buffer;
}

bool MetalDevice::supports_placement_heaps() const noexcept {
    return available();
}

std::unique_ptr<BackendHeap> MetalDevice::create_heap(
    const BackendHeapDesc& desc) {
    if (!available() || desc.size == 0 ||
        !vitreo::memory::host_can_allocate_gpu(desc.size, gpu_working_set(),
                                               "GPU heap")) {
        return nullptr;
    }
    auto heap = std::make_unique<MetalBackendHeap>(m_device, m_command_queue,
                                                   desc);
    if (!heap->valid()) return nullptr;
    if (desc.always_resident) heap->make_resident();
    return heap;
}

std::unique_ptr<BackendTextureBuffer> MetalDevice::create_texture_buffer(
    const BackendBuffer& buffer, PixelFormat pixel_format, u64 first_element,
    unsigned num_elements, bool shader_write) {
    // Every BackendBuffer this device hands out is a MetalBackendBuffer; the
    // codebase is built without RTTI, so the relationship is by construction
    // rather than by dynamic_cast, as it is on every other binding path here.
    const auto* metal_buffer = static_cast<const MetalBackendBuffer*>(&buffer);
    if (!metal_buffer->valid()) return nullptr;
    auto view = std::make_unique<MetalBackendTextureBuffer>(
        m_device, *metal_buffer, pixel_format, first_element, num_elements,
        shader_write);
    if (!view->valid()) return nullptr;
    return view;
}

std::unique_ptr<BackendTextureBuffer> MetalDevice::create_mapped_texture_buffer(
    const BackendBuffer& buffer, PixelFormat pixel_format, u64 first_element,
    unsigned num_elements, u16 component_mapping) {
    const auto* metal_buffer = static_cast<const MetalBackendBuffer*>(&buffer);
    if (!metal_buffer->valid()) return nullptr;
    auto view = std::make_unique<MetalBackendTextureBuffer>(
        m_device, *metal_buffer, pixel_format, first_element, num_elements,
        false, component_mapping);
    if (!view->valid()) return nullptr;
    return view;
}

bool MetalDevice::copy_buffer(BackendBuffer* dst, const BackendBuffer* src) {
    if (!available() || dst == nullptr || src == nullptr) return false;
    if (!dst->valid() || !src->valid()) return false;
    if (dst->desc().byte_width != src->desc().byte_width ||
        dst->desc().byte_width == 0) {
        return false;
    }
    auto* metal_dst = static_cast<MetalBackendBuffer*>(dst);
    const auto* metal_src = static_cast<const MetalBackendBuffer*>(src);
    metal_dst->note_gpu_write(0, dst->desc().byte_width);
    void* dst_handle = metal_dst->native_handle();
    void* src_handle = metal_src->native_handle();
    if (dst_handle == nullptr || src_handle == nullptr) return false;
    metal_src->note_gpu_bind();
    // Either buffer may have been renamed into a slice of a shared pool slab,
    // so its storage starts at native_offset(), not at 0. Copying from and to
    // offset 0 of the slab read another buffer's bytes and wrote into a slice
    // that may belong to someone else, while Map(READ) looked at the right one
    // (d3d11_a10_dispatch_readback_probe: 3/20 reads correct, Windows 20/20).
    MetalSubmitQueue::instance().record_copy_buffer(
        src_handle, dst_handle, dst->desc().byte_width,
        metal_src->native_offset(), metal_dst->native_offset());
    return true;
}

bool MetalDevice::copy_buffer_region(BackendBuffer* dst, u64 dst_offset,
                                     const BackendBuffer* src, u64 src_offset,
                                     u64 bytes) {
    if (!available() || dst == nullptr || src == nullptr) return false;
    if (!dst->valid() || !src->valid() || bytes == 0) return false;
    const u64 dst_width = dst->desc().byte_width;
    const u64 src_width = src->desc().byte_width;
    // Refuse rather than clamp: a caller whose range runs past the end has the
    // wrong offset or the wrong size, and a short copy would leave the tail of
    // the destination holding whatever was there before.
    if (dst_offset > dst_width || bytes > dst_width - dst_offset) return false;
    if (src_offset > src_width || bytes > src_width - src_offset) return false;
    // An overlapping blit inside one buffer has an undefined result, so it is
    // refused instead of producing one of the possible answers.
    if (dst == src && dst_offset < src_offset + bytes &&
        src_offset < dst_offset + bytes) {
        return false;
    }
    auto* metal_dst = static_cast<MetalBackendBuffer*>(dst);
    const auto* metal_src = static_cast<const MetalBackendBuffer*>(src);
    // A copy destination is a GPU write: its storage leaves any pool slice
    // first, or the copy would be lost when that slice is rebuilt from the
    // CPU mirror.
    metal_dst->note_gpu_write(static_cast<usize>(dst_offset),
                              static_cast<usize>(bytes));
    void* dst_handle = metal_dst->native_handle();
    void* src_handle = metal_src->native_handle();
    if (dst_handle == nullptr || src_handle == nullptr) return false;
    // Without this the buffer is updated in place instead of renamed, and a
    // copy recorded now would land in a buffer the GPU is still reading.
    metal_src->note_gpu_bind();
    src_offset += metal_src->native_offset();
    dst_offset += metal_dst->native_offset();
    if (dst_handle == src_handle && dst_offset < src_offset + bytes &&
        src_offset < dst_offset + bytes) return false;
    if ((src_offset | dst_offset | bytes) % 4 != 0) {
        return record_byte_copy((__bridge id<MTLDevice>)m_device, src_handle, src_offset,
                                dst_handle, dst_offset, bytes);
    }
    MetalSubmitQueue::instance().record_copy_buffer(src_handle, dst_handle, bytes, src_offset, dst_offset);
    return true;
}

bool MetalDevice::fill_buffer_region(BackendBuffer* dst, u64 offset,
                                     u64 bytes, u8 value) {
    if (!available() || dst == nullptr || !dst->valid() || bytes == 0) {
        return false;
    }
    const u64 width = dst->desc().byte_width;
    if (offset > width || bytes > width - offset) return false;
    if ((offset % 4) != 0 || (bytes % 4) != 0) return false;
    auto* metal_dst = static_cast<MetalBackendBuffer*>(dst);
    // A GPU write, exactly as a copy destination (copy_buffer_region): the
    // storage leaves any pool slice first, so the handle and slab offset are
    // read after it.
    metal_dst->note_gpu_write(static_cast<usize>(offset),
                              static_cast<usize>(bytes));
    void* dst_handle = metal_dst->native_handle();
    if (dst_handle == nullptr) return false;
    // The slab offset of a DISCARD-renamed buffer counts toward the
    // granularity too: it is where the blit actually lands.
    const u64 at = offset + metal_dst->native_offset();
    if ((at % 4) != 0) return false;
    MetalSubmitQueue::instance().record_fill_buffer(
        dst_handle, static_cast<usize>(at), static_cast<usize>(bytes), value);
    return true;
}

} // namespace vitreo::graphics
