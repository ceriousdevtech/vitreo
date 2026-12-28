// SPDX-License-Identifier: LGPL-2.1-only
#import <Metal/Metal.h>
#import <CoreFoundation/CoreFoundation.h>
#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_backend_pipeline.hpp"
#include "graphics/metal/metal_residency.hpp"
#include "core/base/graphics_shared_switches.hpp"
#include "graphics/metal/metal_gpu_profile.hpp"
#include "graphics/common/frame_profile.hpp"
#include "graphics/metal/metal_gpu_watch.hpp"

#include <cstdio>
#include "metal_command.hpp"

#include "metal_submit_queue.hpp"

#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <utility>

namespace vitreo::graphics {

MetalCommandRecorder::MetalCommandRecorder(void* command_queue)
    : m_queue(command_queue) {
    VITREO_TRACE("[command] recorder created queue=%p\n", command_queue);
}

MetalCommandRecorder::~MetalCommandRecorder() {
    release_constant_slabs();
    for (usize s = 0; s < kStageCount; ++s) {
        m_stage_open[s].reset();
        m_stage_done[s].clear();
        m_stage_wait[s].clear();
        m_stage_recent[s].clear();
    }
    m_vertex_compute.reset();
    if (m_disabled_depth_stencil) {
        CFRelease(m_disabled_depth_stencil);
        m_disabled_depth_stencil = nullptr;
    }
    if (m_dummy_black_texture) {
        CFRelease(m_dummy_black_texture);
        m_dummy_black_texture = nullptr;
    }
    if (m_default_sampler) {
        CFRelease(m_default_sampler);
        m_default_sampler = nullptr;
    }
    // A vertex-side wait fence is often in m_wait_fences as well.
    for (void* fence : m_vertex_wait_fences) {
        const auto in = [&](const std::vector<void*>& v) {
            return std::find(v.begin(), v.end(), fence) != v.end();
        };
        if (!in(m_wait_fences) && !in(m_group_fences) && !in(m_free_fences) &&
            fence != m_open_fence) {
            CFRelease(fence);
        }
    }
    m_vertex_wait_fences.clear();
    for (auto* list : {&m_wait_fences, &m_group_fences, &m_free_fences}) {
        for (void* fence : *list) CFRelease(fence);
        list->clear();
    }
    if (m_open_fence != nullptr) CFRelease(m_open_fence);
    if (m_order_event != nullptr) CFRelease(m_order_event);
    VITREO_TRACE("[command] recorder destroyed\n");
}

// =============================================================================
// Command buffer lifecycle
// =============================================================================

void MetalCommandRecorder::begin() {
    if (m_command_buffer != nullptr) return;
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)m_queue;
    id<MTLCommandBuffer> buf = [queue commandBuffer];
    m_command_buffer = (__bridge_retained void*)buf;
    if (buf != nil) ++m_command_buffer_serial;
    // Do not recycle constant slabs here. Parks commit a command buffer every
    // few hundred render passes to bound encoder size; resetting the 3-slot
    // ring on each of those begins overwrites bone/UV constants the GPU is
    // still reading. Recycle once per Present instead.
    static u32 begin_trace = 0;
    ++begin_trace;
    if (begin_trace <= 8 || (begin_trace & 0x3FFu) == 0) {
        VITREO_TRACE("[command] begin cmd_buf=%p #%u\n", m_command_buffer,
                     begin_trace);
    }
}

void MetalCommandRecorder::ensure_begun() { begin(); }

// =============================================================================
// Render pass
// =============================================================================

void MetalCommandRecorder::begin_render_pass(void* descriptor, const MetalPassAccess& access) {
    end_active_encoder();
    id<MTLCommandBuffer> buf = (__bridge id<MTLCommandBuffer>)m_command_buffer;
    MTLRenderPassDescriptor* desc = (__bridge MTLRenderPassDescriptor*)descriptor;
    if (gpu_watch::enabled()) {
        id<MTLTexture> const color = desc.colorAttachments[0].texture;
        if (color != nil) {
            m_cb_summary.pass(color.width, color.height, true);
        } else {
            m_cb_summary.pass(desc.renderTargetWidth, desc.renderTargetHeight,
                              desc.depthAttachment.texture != nil);
        }
    }
    id<MTLRenderCommandEncoder> enc = nil;
    if (gpu_profile::enabled()) {
        enc = (__bridge_transfer id<MTLRenderCommandEncoder>)
            gpu_profile::begin_render(m_profile, m_queue, m_command_buffer,
                                      descriptor);
    }
    if (enc != nil) {
        if (timestamp_samples::active()) timestamp_samples::note_unsampled(m_ts);
    } else {
        enc = (__bridge_transfer id<MTLRenderCommandEncoder>)
            timestamp_render_encoder(descriptor);
    }
    if (enc == nil) enc = [buf renderCommandEncoderWithDescriptor:desc];
    ++m_cb_encoders;
    if (frame_profile::enabled()) [[unlikely]] {
        frame_profile::add(frame_profile::Counter::RenderEncoders);
    }
    if (enc == nil) {
        m_render_encoder = nullptr;
        return;
    }
    m_render_encoder = (__bridge_retained void*)enc;
    open_debug_groups(m_render_encoder);
    ordering_encoder_began(m_render_encoder, 0, &access);
    reset_render_state_cache();
    static u32 pass_trace = 0;
    ++pass_trace;
    if (pass_trace <= 8 || (pass_trace & 0x3FFu) == 0) {
        VITREO_TRACE("[command] begin_render_pass enc=%p #%u\n",
                     m_render_encoder, pass_trace);
    }
}

void MetalCommandRecorder::set_visibility_counting(usize offset) {
    if (m_render_encoder == nullptr) return;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setVisibilityResultMode:MTLVisibilityResultModeCounting
                          offset:offset];
}

void MetalCommandRecorder::end_render_pass() {
    if (m_render_encoder) {
        close_debug_groups(m_render_encoder);
        ordering_encoder_ending(m_render_encoder, 0);
        if (m_profile) gpu_profile::end_render(m_profile.get(), m_render_encoder);
        id<MTLRenderCommandEncoder> enc =
            (__bridge_transfer id<MTLRenderCommandEncoder>)m_render_encoder;
        [enc endEncoding];
        m_render_encoder = nullptr;
        // Drop the bound-state cache with the encoder. The cache describes
        // what this encoder had bound; leaving it set means the next pass can
        // early-return out of a setter it actually needed, and -- worse --
        // makes a stale-encoder bug present as a skip rather than a fault.
        reset_render_state_cache();
        VITREO_TRACE("[command] end_render_pass\n");
    }
}

// =============================================================================
// Render state
// =============================================================================

bool MetalCommandRecorder::set_render_pipeline(void* pso) {
    if (m_render_encoder == nullptr) return false;
    if (m_render_pipeline_bound && m_render_pipeline == pso) return true;
    void* const native = metal_pipeline_state_of(pso);
    if (native == nullptr) {
        m_render_pipeline_bound = false;
        return false;
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLRenderPipelineState> const state =
        (__bridge id<MTLRenderPipelineState>)native;
    [enc setRenderPipelineState:state];
    m_render_pipeline = pso;
    if (m_profile) gpu_profile::note_pipeline(m_profile.get(), state.label.UTF8String, true);
    if (gpu_watch::enabled()) {
        m_cb_summary.pipeline(native);
    }
    m_render_pipeline_bound = true;
    return true;
}

void MetalCommandRecorder::set_depth_stencil(void* state) {
    if (m_render_encoder == nullptr) return;
    if (state == nullptr) {
        state = disabled_depth_stencil();
        if (state == nullptr) return;
    }
    if (m_depth_stencil_bound && m_depth_stencil == state) return;
    VITREO_TRACE("[command] set_depth_stencil enc=%p state=%p\n",
                 m_render_encoder, state);
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLDepthStencilState> const ds = (__bridge id<MTLDepthStencilState>)state;
    [enc setDepthStencilState:ds];
    m_depth_stencil = state;
    m_depth_stencil_bound = true;
}

void* MetalCommandRecorder::disabled_depth_stencil() {
    if (m_disabled_depth_stencil != nullptr) {
        return m_disabled_depth_stencil;
    }
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)m_queue;
    if (queue == nil || queue.device == nil) {
        return nullptr;
    }
    MTLDepthStencilDescriptor* desc = [[MTLDepthStencilDescriptor alloc] init];
    desc.depthCompareFunction = MTLCompareFunctionAlways;
    desc.depthWriteEnabled = NO;
    id<MTLDepthStencilState> ds =
        [queue.device newDepthStencilStateWithDescriptor:desc];
    if (ds == nil) {
        return nullptr;
    }
    m_disabled_depth_stencil = (__bridge_retained void*)ds;
    return m_disabled_depth_stencil;
}

void* MetalCommandRecorder::dummy_black_texture() {
    if (m_dummy_black_texture != nullptr) {
        return m_dummy_black_texture;
    }
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)m_queue;
    if (queue == nil || queue.device == nil) {
        return nullptr;
    }
    MTLTextureDescriptor* desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                     width:1
                                    height:1
                                 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [queue.device newTextureWithDescriptor:desc];
    if (tex == nil) {
        return nullptr;
    }
    const u32 pixel = 0;
    [tex replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
           mipmapLevel:0
             withBytes:&pixel
           bytesPerRow:4];
    m_dummy_black_texture = (__bridge_retained void*)tex;
    return m_dummy_black_texture;
}

void* MetalCommandRecorder::default_sampler() {
    if (m_default_sampler != nullptr) {
        return m_default_sampler;
    }
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)m_queue;
    if (queue == nil || queue.device == nil) {
        return nullptr;
    }
    MTLSamplerDescriptor* desc = [[MTLSamplerDescriptor alloc] init];
    desc.minFilter = MTLSamplerMinMagFilterLinear;
    desc.magFilter = MTLSamplerMinMagFilterLinear;
    desc.mipFilter = MTLSamplerMipFilterNotMipmapped;
    desc.sAddressMode = MTLSamplerAddressModeClampToEdge;
    desc.tAddressMode = MTLSamplerAddressModeClampToEdge;
    desc.rAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> sampler =
        [queue.device newSamplerStateWithDescriptor:desc];
    if (sampler == nil) {
        return nullptr;
    }
    m_default_sampler = (__bridge_retained void*)sampler;
    return m_default_sampler;
}

namespace {

constexpr usize kMetalInlineBytesLimit = 4096;
constexpr usize kConstantSlabBytes = 1024 * 1024;

[[nodiscard]] id<MTLBuffer> slab_mtl(void* buffer) {
    return buffer ? (__bridge id<MTLBuffer>)buffer : nil;
}

} // namespace

void MetalCommandRecorder::recycle_constant_slabs_after_present() {
    advance_inline_constant_frame();
}

void MetalCommandRecorder::advance_inline_constant_frame() {
    m_constant_frame = (m_constant_frame + 1u) % kConstantFrames;
    // Only hand these slabs back once the GPU has finished the work that read
    // them. Advancing a Present ring is not evidence of that: at a high frame
    // rate the CPU laps the ring while draws are still in flight, and the
    // memcpy below would then overwrite constants a queued draw has not
    // consumed -- displacing vertices while topology and static geometry stay
    // correct. Still live: leave the slabs marked used, so bind_large_constants
    // grows into a new slab instead of reusing storage the GPU is reading.
    const u64 done = MetalSubmitQueue::instance().completed_generation();
    if (m_constant_slot_gen[m_constant_frame] > done) {
        return;
    }
    m_vs_constant_slab = 0;
    m_ps_constant_slab = 0;
    for (ConstantSlab& slab : m_vs_constant_slabs[m_constant_frame]) {
        slab.used = 0;
    }
    for (ConstantSlab& slab : m_ps_constant_slabs[m_constant_frame]) {
        slab.used = 0;
    }
    m_constant_slot_gen[m_constant_frame] = 0;
}

void MetalCommandRecorder::release_constant_slabs() {
    auto release_frames =
        [](std::array<std::vector<ConstantSlab>, kConstantFrames>& frames) {
            for (auto& frame : frames) {
                for (ConstantSlab& slab : frame) {
                    if (slab.buffer) {
                        CFRelease(slab.buffer);
                        slab.buffer = nullptr;
                    }
                }
                frame.clear();
            }
        };
    release_frames(m_vs_constant_slabs);
    release_frames(m_ps_constant_slabs);
}

namespace {
/// VITREO_GPU_DUMP=1: print the exact bytes the GPU will read for a draw.
/// Every buffer on Apple Silicon here is MTLResourceStorageModeShared, so the
/// CPU sees the same memory the vertex fetch and constant reads see. This is
/// the poor man's Metal frame capture: it answers "did the data survive to
/// the GPU boundary" without Xcode.
[[nodiscard]] bool gpu_dump_enabled() noexcept {
    static const bool on = switches::graphics_shared::gpu_dump.enabled();
    return on;
}
void gpu_dump_floats(const char* tag, const void* base, usize byte_offset,
                     unsigned nfloats) {
    const float* f = reinterpret_cast<const float*>(
        static_cast<const u8*>(base) + byte_offset);
    std::fprintf(stderr, "[gpu-dump] %s +%zu:", tag, byte_offset);
    for (unsigned i = 0; i < nfloats; ++i) {
        std::fprintf(stderr, " %.6g", f[i]);
    }
    std::fputc('\n', stderr);
}
} // namespace

void MetalCommandRecorder::set_vertex_buffer(void* buffer, usize offset, u32 index,
                                             u32 stride) {
    if (gpu_dump_enabled() && index >= 16 && buffer != nullptr) {
        __unsafe_unretained id<MTLBuffer> const b = (__bridge id<MTLBuffer>)buffer;
        if ([b contents] != nullptr) {
            std::fprintf(stderr,
                         "[gpu-dump] vertex stream idx=%u off=%zu len=%zu\n",
                         index, offset, (usize)[b length]);
            // First vertex's first 8 floats, and bytes 80..95 (a 96-byte
            // stride's 6th attribute, blend indices).
            gpu_dump_floats("v0[0..7]", [b contents], offset, 8);
            if ([b length] >= offset + 96) {
                gpu_dump_floats("v0[attr5]", [b contents], offset + 80, 4);
            }
            if ([b length] >= offset + 192) {
                gpu_dump_floats("v1[0..7]", [b contents], offset + 96, 8);
                gpu_dump_floats("v1[attr5]", [b contents], offset + 176, 4);
            }
        }
    }
    if (index < kCachedBufferSlots && m_vertex_buffer_bound[index] &&
        m_vertex_buffers[index] == buffer &&
        m_vertex_buffer_offsets[index] == offset &&
        m_vertex_buffer_strides[index] == stride) {
        return;
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLBuffer> const buf = (__bridge id<MTLBuffer>)buffer;
    if (stride != kStaticStride) {
        // A dynamic-stride pipeline (only built on macOS 14+).
        if (@available(macOS 14.0, *)) {
            [enc setVertexBuffer:buf offset:offset attributeStride:stride atIndex:index];
        }
    } else {
        [enc setVertexBuffer:buf offset:offset atIndex:index];
    }
    // Inline constants live at index 0: a buffer bound there replaces them.
    if (index == 0) m_vs_bytes_bound = false;
    if (index < kCachedBufferSlots) {
        m_vertex_buffers[index] = buffer;
        m_vertex_buffer_offsets[index] = offset;
        m_vertex_buffer_bound[index] = true;
        m_vertex_buffer_strides[index] = stride;
    }
}


void MetalCommandRecorder::bind_large_constants(bool vertex, const void* data,
                                                usize length, u32 index) {
    if (m_render_encoder == nullptr || m_queue == nullptr || data == nullptr ||
        length == 0) {
        return;
    }
    if (gpu_dump_enabled() && vertex) {
        std::fprintf(stderr, "[gpu-dump] vs constants len=%zu idx=%u\n",
                     length, index);
        gpu_dump_floats("c0", data, 0, 4);
        gpu_dump_floats("c1", data, 16, 4);
        if (length >= 192u * 16u + 16u) gpu_dump_floats("c188", data, 188u*16u, 4);
        if (length >= 192u * 16u)      gpu_dump_floats("c191", data, 191u*16u, 4);
    }
    bool& bound = vertex ? m_vs_bytes_bound : m_ps_bytes_bound;
    std::vector<u8>& last = vertex ? m_vs_bytes_last : m_ps_bytes_last;
    if (bound && last.size() == length &&
        std::memcmp(last.data(), data, length) == 0) {
        return;
    }
    id<MTLRenderCommandEncoder> enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    // Apple documents set*Bytes as at most 4 KiB. Stay strictly under that
    // so a 256-register VS constant file (exactly 4096 bytes, typical of
    // c[a0]/c[aL] palette skinning) takes the bump-allocated slab path
    // rather than risking an encoder error at the limit. Inline copies
    // live in the command stream; slabs must not be recycled until Present.
    if (length < kMetalInlineBytesLimit) {
        if (vertex) {
            [enc setVertexBytes:data length:length atIndex:index];
            if (index < kCachedBufferSlots) m_vertex_buffer_bound[index] = false;
        } else {
            [enc setFragmentBytes:data length:length atIndex:index];
            if (index < kCachedBufferSlots) {
                m_fragment_buffer_bound[index] = false;
            }
        }
        bound = true;
        last.assign(static_cast<const u8*>(data),
                    static_cast<const u8*>(data) + length);
        return;
    }

    auto& slabs = vertex ? m_vs_constant_slabs[m_constant_frame]
                         : m_ps_constant_slabs[m_constant_frame];
    u32& slab_index = vertex ? m_vs_constant_slab : m_ps_constant_slab;
    constexpr usize kAlign = 256;
    const usize need = (length + kAlign - 1u) & ~(kAlign - 1u);
    if (slabs.empty()) {
        slab_index = 0;
    }
    auto ensure_slab = [&](u32 which) -> ConstantSlab* {
        if (which < slabs.size()) return &slabs[which];
        id<MTLDevice> device =
            [(__bridge id<MTLCommandQueue>)m_queue device];
        const usize cap = std::max(need, kConstantSlabBytes);
        id<MTLBuffer> buf =
            [device newBufferWithLength:cap
                                options:MTLResourceStorageModeShared];
        if (buf == nil) return nullptr;
        ConstantSlab slab;
        slab.buffer = (__bridge_retained void*)buf;
        slab.capacity = cap;
        slab.used = 0;
        slabs.push_back(slab);
        return &slabs.back();
    };

    ConstantSlab* slab = ensure_slab(slab_index);
    if (slab == nullptr) return;
    usize start = (slab->used + kAlign - 1u) & ~(kAlign - 1u);
    if (start + need > slab->capacity) {
        ++slab_index;
        slab = ensure_slab(slab_index);
        if (slab == nullptr) return;
        start = 0;
    }
    id<MTLBuffer> buf = slab_mtl(slab->buffer);
    if (buf == nil || [buf contents] == nullptr) return;
    std::memcpy(static_cast<u8*>([buf contents]) + start, data, length);
    slab->used = start + need;
    // Pin this frame's slabs until the GPU retires the list being recorded.
    {
        const u64 gen = MetalSubmitQueue::instance().recording_generation();
        if (gen > m_constant_slot_gen[m_constant_frame]) {
            m_constant_slot_gen[m_constant_frame] = gen;
        }
    }
    if (vertex) {
        [enc setVertexBuffer:buf offset:start atIndex:index];
        if (index < kCachedBufferSlots) {
            m_vertex_buffers[index] = slab->buffer;
            m_vertex_buffer_offsets[index] = start;
            m_vertex_buffer_bound[index] = true;
            m_vertex_buffer_strides[index] = kStaticStride;
        }
    } else {
        [enc setFragmentBuffer:buf offset:start atIndex:index];
        if (index < kCachedBufferSlots) {
            m_fragment_buffers[index] = slab->buffer;
            m_fragment_buffer_offsets[index] = start;
            m_fragment_buffer_bound[index] = true;
        }
    }
    bound = true;
    last.assign(static_cast<const u8*>(data),
                static_cast<const u8*>(data) + length);
}

void MetalCommandRecorder::set_fragment_buffer(void* buffer, usize offset, u32 index) {
    if (index < kCachedBufferSlots && m_fragment_buffer_bound[index] &&
        m_fragment_buffers[index] == buffer &&
        m_fragment_buffer_offsets[index] == offset) {
        return;
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLBuffer> const buf = (__bridge id<MTLBuffer>)buffer;
    [enc setFragmentBuffer:buf offset:offset atIndex:index];
    if (index == 0) m_ps_bytes_bound = false;
    if (index < kCachedBufferSlots) {
        m_fragment_buffers[index] = buffer;
        m_fragment_buffer_offsets[index] = offset;
        m_fragment_buffer_bound[index] = true;
    }
}

void MetalCommandRecorder::set_vertex_bytes(const void* data, usize length,
                                            u32 index) {
    bind_large_constants(true, data, length, index);
}

void MetalCommandRecorder::set_fragment_bytes(const void* data, usize length,
                                              u32 index) {
    bind_large_constants(false, data, length, index);
}

void MetalCommandRecorder::set_vertex_texture(void* texture, u32 index) {
    if (m_render_encoder == nullptr) return;
    if (texture == nullptr) {
        texture = dummy_black_texture();
        if (texture == nullptr) return;
    }
    if (index < kCachedTextureSlots && m_vertex_texture_bound[index] &&
        m_vertex_textures[index] == texture) {
        return;
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLTexture> const tex = (__bridge id<MTLTexture>)texture;
    [enc setVertexTexture:tex atIndex:index];
    m_texture_slots_empty = false;
    if (index < kCachedTextureSlots) {
        m_vertex_textures[index] = texture;
        m_vertex_texture_bound[index] = true;
    }
}

void MetalCommandRecorder::set_mesh_buffer(void* buffer, usize offset,
                                           u32 index) {
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setMeshBuffer:(__bridge id<MTLBuffer>)buffer offset:offset
               atIndex:index];
}

void MetalCommandRecorder::set_mesh_bytes(const void* data, usize length,
                                          u32 index) {
    if (data == nullptr || length == 0) return;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setMeshBytes:data length:length atIndex:index];
}

void MetalCommandRecorder::set_mesh_texture(void* texture, u32 index) {
    if (texture == nullptr) {
        texture = dummy_black_texture();
        if (texture == nullptr) return;
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setMeshTexture:(__bridge id<MTLTexture>)texture atIndex:index];
}

void MetalCommandRecorder::set_mesh_sampler(void* sampler, u32 index) {
    if (sampler == nullptr) return;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setMeshSamplerState:(__bridge id<MTLSamplerState>)sampler
                     atIndex:index];
}

void MetalCommandRecorder::set_object_bytes(const void* data, usize length,
                                            u32 index) {
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setObjectBytes:data length:length atIndex:index];
}

void MetalCommandRecorder::memory_barrier_vertex_to_mesh() {
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc memoryBarrierWithScope:MTLBarrierScopeBuffers
                    afterStages:MTLRenderStageVertex
                   beforeStages:MTLRenderStageObject | MTLRenderStageMesh];
}

void MetalCommandRecorder::memory_barrier_vertex_to_vertex() {
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc memoryBarrierWithScope:MTLBarrierScopeBuffers
                    afterStages:MTLRenderStageVertex
                   beforeStages:MTLRenderStageVertex];
}

void MetalCommandRecorder::memory_barrier_mesh_to_mesh() {
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc memoryBarrierWithScope:MTLBarrierScopeBuffers
                    afterStages:MTLRenderStageObject | MTLRenderStageMesh
                   beforeStages:MTLRenderStageObject | MTLRenderStageMesh];
}

void MetalCommandRecorder::memory_barrier_fragment_writes() {
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures
                    afterStages:MTLRenderStageFragment
                   beforeStages:MTLRenderStageVertex | MTLRenderStageFragment];
}

void MetalCommandRecorder::memory_barrier_fragment_resources(
    void* const* resources, u32 count) {
    if (count == 0 || resources == nullptr || m_render_encoder == nullptr) {
        return;
    }
    id<MTLResource> named[32];
    NSUInteger n = 0;
    for (u32 i = 0; i < count && n < 32; ++i) {
        if (resources[i] == nullptr) continue;
        id<MTLResource> resource = (__bridge id<MTLResource>)resources[i];
        bool seen = false;
        for (NSUInteger j = 0; j < n; ++j) {
            if (named[j] == resource) {
                seen = true;
                break;
            }
        }
        if (!seen) named[n++] = resource;
    }
    if (n == 0) return;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc memoryBarrierWithResources:named
                              count:n
                        afterStages:MTLRenderStageFragment
                       beforeStages:MTLRenderStageVertex | MTLRenderStageFragment];
}

void MetalCommandRecorder::draw_mesh(u32 object_threadgroups,
                                     u32 threads_per_object,
                                     u32 threads_per_mesh) {
    if (m_profile) {
        gpu_profile::note_draw(m_profile.get(), m_render_encoder, object_threadgroups != 0);
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc drawMeshThreadgroups:MTLSizeMake(object_threadgroups, 1, 1)
        threadsPerObjectThreadgroup:MTLSizeMake(threads_per_object, 1, 1)
          threadsPerMeshThreadgroup:MTLSizeMake(threads_per_mesh, 1, 1)];
}

void MetalCommandRecorder::draw_mesh_grid(const std::array<u32, 3>& grid,
                                          const std::array<u32, 3>& object_shape,
                                          const std::array<u32, 3>& mesh_shape,
                                          void* indirect, usize indirect_offset) {
    if (m_profile) {
        const bool has_work = indirect != nullptr ||
            (grid[0] != 0 && grid[1] != 0 && grid[2] != 0);
        gpu_profile::note_draw(m_profile.get(), m_render_encoder, has_work);
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    const MTLSize object = MTLSizeMake(object_shape[0], object_shape[1], object_shape[2]);
    const MTLSize mesh = MTLSizeMake(mesh_shape[0], mesh_shape[1], mesh_shape[2]);
    if (indirect != nullptr) {
        [enc drawMeshThreadgroupsWithIndirectBuffer:(__bridge id<MTLBuffer>)indirect
                               indirectBufferOffset:indirect_offset
                        threadsPerObjectThreadgroup:object
                          threadsPerMeshThreadgroup:mesh];
        return;
    }
    [enc drawMeshThreadgroups:MTLSizeMake(grid[0], grid[1], grid[2])
        threadsPerObjectThreadgroup:object
          threadsPerMeshThreadgroup:mesh];
}

void MetalCommandRecorder::set_object_buffer(void* buffer, usize offset, u32 index) {
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setObjectBuffer:(__bridge id<MTLBuffer>)buffer offset:offset atIndex:index];
}

void MetalCommandRecorder::set_fragment_texture(void* texture, u32 index) {
    if (texture == nullptr) {
        texture = dummy_black_texture();
        if (texture == nullptr) return;
    }
    if (index < kCachedTextureSlots && m_fragment_texture_bound[index] &&
        m_fragment_textures[index] == texture) {
        return;
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLTexture> const tex = (__bridge id<MTLTexture>)texture;
    [enc setFragmentTexture:tex atIndex:index];
    m_texture_slots_empty = false;
    if (index < kCachedTextureSlots) {
        m_fragment_textures[index] = texture;
        m_fragment_texture_bound[index] = true;
    }
}

void MetalCommandRecorder::set_vertex_sampler(void* sampler, u32 index) {
    if (m_render_encoder == nullptr) return;
    if (sampler == nullptr) {
        sampler = default_sampler();
        if (sampler == nullptr) return;
    }
    if (index < kCachedTextureSlots && m_vertex_sampler_bound[index] &&
        m_vertex_samplers[index] == sampler) {
        return;
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLSamplerState> const s = (__bridge id<MTLSamplerState>)sampler;
    [enc setVertexSamplerState:s atIndex:index];
    m_texture_slots_empty = false;
    if (index < kCachedTextureSlots) {
        m_vertex_samplers[index] = sampler;
        m_vertex_sampler_bound[index] = true;
    }
}

void MetalCommandRecorder::set_fragment_sampler(void* sampler, u32 index) {
    if (sampler == nullptr) {
        sampler = default_sampler();
        if (sampler == nullptr) return;
    }
    if (index < kCachedTextureSlots && m_fragment_sampler_bound[index] &&
        m_fragment_samplers[index] == sampler) {
        return;
    }
    __unsafe_unretained id<MTLSamplerState> const s = (__bridge id<MTLSamplerState>)sampler;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setFragmentSamplerState:s atIndex:index];
    m_texture_slots_empty = false;
    if (index < kCachedTextureSlots) {
        m_fragment_samplers[index] = sampler;
        m_fragment_sampler_bound[index] = true;
    }
}

void MetalCommandRecorder::empty_texture_slots() {
    if (m_texture_slots_empty) return;
    for (u32 slot = 0; slot < kCachedTextureSlots; ++slot) {
        set_fragment_texture(nullptr, slot);
        set_fragment_sampler(nullptr, slot);
        set_vertex_texture(nullptr, slot);
        set_vertex_sampler(nullptr, slot);
    }
    m_texture_slots_empty = true;
}

void MetalCommandRecorder::set_viewport(f64 x, f64 y, f64 w, f64 h,
                                        f64 znear, f64 zfar) {
    const std::array<f64, 6> viewport{x, y, w, h, znear, zfar};
    if (m_viewport_bound && m_viewport == viewport) return;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    MTLViewport vp = { x, y, w, h, znear, zfar };
    [enc setViewport:vp];
    m_viewport = viewport;
    m_viewport_bound = true;
}

void MetalCommandRecorder::set_scissor(u32 x, u32 y, u32 w, u32 h) {
    const std::array<u32, 4> scissor{x, y, w, h};
    if (m_scissor_bound && m_scissor == scissor) return;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    MTLScissorRect rect = { x, y, w, h };
    [enc setScissorRect:rect];
    m_scissor = scissor;
    m_scissor_bound = true;
}

void MetalCommandRecorder::draw_patches(void* factors, usize factors_offset,
                                        u32 control_points, u32 patch_start,
                                        u32 patch_count, u32 instance_count,
                                        u32 first_instance, void* indirect,
                                        usize indirect_offset) {
    if (m_profile) {
        gpu_profile::note_draw(m_profile.get(), m_render_encoder,
                               patch_count != 0 || indirect != nullptr);
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setTessellationFactorBuffer:(__bridge id<MTLBuffer>)factors
                              offset:factors_offset
                      instanceStride:0];
    if (indirect != nullptr) {
        [enc drawPatches:control_points
               patchIndexBuffer:nil
         patchIndexBufferOffset:0
                 indirectBuffer:(__bridge id<MTLBuffer>)indirect
           indirectBufferOffset:indirect_offset];
        return;
    }
    [enc drawPatches:control_points
               patchStart:patch_start
               patchCount:patch_count
         patchIndexBuffer:nil
    patchIndexBufferOffset:0
            instanceCount:std::max(instance_count, 1u)
             baseInstance:first_instance];
}

void MetalCommandRecorder::set_viewports(const std::array<float, 6>* viewports,
                                         const std::array<u32, 4>* scissors,
                                         u32 count) {
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    std::array<MTLViewport, BACKEND_MAX_VIEWPORTS> vps{};
    std::array<MTLScissorRect, BACKEND_MAX_VIEWPORTS> rects{};
    count = std::min<u32>(count, BACKEND_MAX_VIEWPORTS);
    for (u32 i = 0; i < count; ++i) {
        const auto& v = viewports[i];
        vps[i] = {v[0], v[1], v[2], v[3], v[4], v[5]};
        rects[i] = {scissors[i][0], scissors[i][1], scissors[i][2],
                    scissors[i][3]};
    }
    [enc setViewports:vps.data() count:count];
    [enc setScissorRects:rects.data() count:count];
    m_viewport_bound = false;
    m_scissor_bound = false;
}

void MetalCommandRecorder::set_cull_mode(u32 mode) {
    if (m_cull_mode_bound && m_cull_mode == mode) return;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setCullMode:(MTLCullMode)mode];
    m_cull_mode = mode;
    m_cull_mode_bound = true;
}

void MetalCommandRecorder::set_triangle_fill_mode(u32 mode) {
    if (m_triangle_fill_mode_bound && m_triangle_fill_mode == mode) return;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setTriangleFillMode:(MTLTriangleFillMode)mode];
    m_triangle_fill_mode = mode;
    m_triangle_fill_mode_bound = true;
}

void MetalCommandRecorder::set_depth_clip_mode(u32 mode) {
    if (m_depth_clip_mode_bound && m_depth_clip_mode == mode) return;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setDepthClipMode:(MTLDepthClipMode)mode];
    m_depth_clip_mode = mode;
    m_depth_clip_mode_bound = true;
}

void MetalCommandRecorder::set_depth_bias(f32 bias, f32 slope_scale,
                                          f32 clamp) {
    const std::array<f32, 3> value{bias, slope_scale, clamp};
    if (m_depth_bias_bound && m_depth_bias == value) return;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setDepthBias:bias slopeScale:slope_scale clamp:clamp];
    m_depth_bias = value;
    m_depth_bias_bound = true;
}

void MetalCommandRecorder::set_front_facing(u32 winding) {
    if (m_front_facing_bound && m_front_facing == winding) return;
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setFrontFacingWinding:(MTLWinding)winding];
    m_front_facing = winding;
    m_front_facing_bound = true;
}

void MetalCommandRecorder::reset_render_state_cache() {
    m_declared_logs.clear();
    m_log_encoder = nullptr;
    m_resource_usage.clear();
    m_resource_encoder = nullptr;
    m_render_pipeline_bound = false;
    m_depth_stencil_bound = false;
    m_viewport_bound = false;
    m_scissor_bound = false;
    m_cull_mode_bound = false;
    m_triangle_fill_mode_bound = false;
    m_depth_clip_mode_bound = false;
    m_depth_bias_bound = false;
    m_front_facing_bound = false;
    m_vertex_buffer_bound.fill(false);
    m_fragment_buffer_bound.fill(false);
    m_vertex_texture_bound.fill(false);
    m_vertex_sampler_bound.fill(false);
    m_texture_slots_empty = false;
    m_fragment_texture_bound.fill(false);
    m_fragment_sampler_bound.fill(false);
    m_vs_bytes_bound = false;
    m_ps_bytes_bound = false;
}

void MetalCommandRecorder::set_blend_color(f32 r, f32 g, f32 b, f32 a) {
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc setBlendColorRed:r green:g blue:b alpha:a];
}

void MetalCommandRecorder::set_stencil_reference(u32 ref) {
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    if (ref & kSeparateStencilReference) {
        [enc setStencilFrontReferenceValue:(ref & 0xFFu) backReferenceValue:((ref >> 8) & 0xFFu)];
    } else {
        [enc setStencilReferenceValue:ref];
    }
}

// =============================================================================
// Draw calls
// =============================================================================

void MetalCommandRecorder::draw(u32 primitive_type, u32 vertex_count, u32 start) {
    if (m_profile) {
        gpu_profile::note_draw(m_profile.get(), m_render_encoder, vertex_count != 0, vertex_count);
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    [enc drawPrimitives:(MTLPrimitiveType)primitive_type
            vertexStart:start
            vertexCount:vertex_count];
}

void MetalCommandRecorder::draw_indexed(u32 primitive_type, u32 index_count,
                                        u32 index_type, void* index_buffer,
                                        usize offset) {
    if (m_profile) {
        gpu_profile::note_draw(m_profile.get(), m_render_encoder, index_count != 0, index_count);
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLBuffer> const ibuf = (__bridge id<MTLBuffer>)index_buffer;
    [enc drawIndexedPrimitives:(MTLPrimitiveType)primitive_type
                    indexCount:index_count
                     indexType:(MTLIndexType)index_type
                   indexBuffer:ibuf
             indexBufferOffset:offset];
}

namespace {
/// VITREO_GPU_WATCH_SPLIT: also name every draw's size in the command-buffer
/// summary, so a stuck single-pass buffer shows which draw is enormous.
bool split_draw_notes() {
    const bool on = switches::graphics_metal::gpu_watch_split.enabled();
    return on;
}
}  // namespace

void MetalCommandRecorder::draw_instanced(u32 primitive_type, u32 vertex_count,
                                          u32 instance_count, u32 start_vertex,
                                          u32 start_instance) {
    if (m_profile) {
        const u64 vertices = static_cast<u64>(vertex_count) * instance_count;
        gpu_profile::note_draw(m_profile.get(), m_render_encoder, vertices != 0, vertices);
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    if (split_draw_notes()) {
        char note[64];
        std::snprintf(note, sizeof(note), "d(v%u,i%u,b%u)", vertex_count,
                      instance_count, start_instance);
        m_cb_summary.note(note);
    }
    [enc drawPrimitives:(MTLPrimitiveType)primitive_type
            vertexStart:start_vertex
            vertexCount:vertex_count
          instanceCount:instance_count
           baseInstance:start_instance];
}

void MetalCommandRecorder::draw_indexed_instanced(u32 primitive_type, u32 index_count,
                                                  u32 index_type, void* index_buffer,
                                                  usize offset, u32 instance_count,
                                                  i32 base_vertex, u32 start_instance) {
    if (m_profile) {
        const u64 indices = static_cast<u64>(index_count) * instance_count;
        gpu_profile::note_draw(m_profile.get(), m_render_encoder, indices != 0, indices);
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLBuffer> const ibuf = (__bridge id<MTLBuffer>)index_buffer;
    if (split_draw_notes()) {
        char note[64];
        std::snprintf(note, sizeof(note), "di(n%u,i%u,b%u)", index_count,
                      instance_count, start_instance);
        m_cb_summary.note(note);
    }
    [enc drawIndexedPrimitives:(MTLPrimitiveType)primitive_type
                    indexCount:index_count
                     indexType:(MTLIndexType)index_type
                   indexBuffer:ibuf
             indexBufferOffset:offset
                 instanceCount:instance_count
                    baseVertex:base_vertex
                  baseInstance:start_instance];
}

// D3D and Metal spell the indirect argument block identically, so the guest's
// buffer is handed to Metal unmodified rather than read back and repacked.
//
//   D3D12_DRAW_ARGUMENTS         {VertexCountPerInstance, InstanceCount,
//                                 StartVertexLocation, StartInstanceLocation}
//   MTLDrawPrimitivesIndirectArguments
//                                {vertexCount, instanceCount, vertexStart,
//                                 baseInstance}
//
//   D3D12_DRAW_INDEXED_ARGUMENTS {IndexCountPerInstance, InstanceCount,
//                                 StartIndexLocation, BaseVertexLocation (INT),
//                                 StartInstanceLocation}
//   MTLDrawIndexedPrimitivesIndirectArguments
//                                {indexCount, instanceCount, indexStart,
//                                 baseVertex (int32), baseInstance}
//
// Same members, same order, same signedness. Learn documents the D3D11 indirect
// buffers as carrying "data that matches the argument list" of the direct call,
// and the D3D12 structs above name that layout explicitly. Reading the counts on
// the CPU would defeat the point of the API: the whole purpose is that the GPU
// wrote them and the CPU never sees them.

void MetalCommandRecorder::draw_instanced_indirect(u32 primitive_type,
                                                   void* args_buffer,
                                                   usize args_offset) {
    if (m_profile) {
        gpu_profile::note_draw(m_profile.get(), m_render_encoder, 1);
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLBuffer> const args = (__bridge id<MTLBuffer>)args_buffer;
    if (split_draw_notes()) m_cb_summary.note("d-indirect");
    [enc drawPrimitives:(MTLPrimitiveType)primitive_type
          indirectBuffer:args
    indirectBufferOffset:args_offset];
}

void MetalCommandRecorder::draw_indexed_instanced_indirect(
    u32 primitive_type, u32 index_type, void* index_buffer, usize index_offset,
    void* args_buffer, usize args_offset) {
    if (m_profile) {
        gpu_profile::note_draw(m_profile.get(), m_render_encoder, 1);
    }
    __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLBuffer> const ibuf = (__bridge id<MTLBuffer>)index_buffer;
    __unsafe_unretained id<MTLBuffer> const args = (__bridge id<MTLBuffer>)args_buffer;
    if (split_draw_notes()) m_cb_summary.note("di-indirect");
    [enc drawIndexedPrimitives:(MTLPrimitiveType)primitive_type
                    indexType:(MTLIndexType)index_type
                  indexBuffer:ibuf
            indexBufferOffset:index_offset
               indirectBuffer:args
         indirectBufferOffset:args_offset];
}

void MetalCommandRecorder::draw_indirect_run(
    bool indexed, u32 primitive_type, u32 index_type, void* index_buffer,
    usize index_offset, void* args_buffer, usize args_offset, usize stride,
    u32 count) {
    if (m_profile) {
        gpu_profile::note_draw(m_profile.get(), m_render_encoder, count);
    }
    // Unretained: the op that names these keeps them alive, and a retain
    // and release pair per draw is an atomic the encode lanes share.
    __unsafe_unretained id<MTLRenderCommandEncoder> enc =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    __unsafe_unretained id<MTLBuffer> ibuf = (__bridge id<MTLBuffer>)index_buffer;
    __unsafe_unretained id<MTLBuffer> args = (__bridge id<MTLBuffer>)args_buffer;
    const bool notes = split_draw_notes();
    for (u32 i = 0; i < count; ++i) {
        const usize at = args_offset + static_cast<usize>(i) * stride;
        if (indexed) {
            if (notes) m_cb_summary.note("di-indirect");
            [enc drawIndexedPrimitives:(MTLPrimitiveType)primitive_type
                            indexType:(MTLIndexType)index_type
                          indexBuffer:ibuf
                    indexBufferOffset:index_offset
                       indirectBuffer:args
                 indirectBufferOffset:at];
        } else {
            if (notes) m_cb_summary.note("d-indirect");
            [enc drawPrimitives:(MTLPrimitiveType)primitive_type
                 indirectBuffer:args
           indirectBufferOffset:at];
        }
    }
}

/// @p handles as useResources: takes them. Something else keeps them alive: a
/// strong copy cost a retain and a release per entry, thousands per encoder.
static __unsafe_unretained id<MTLResource> const* unretained_resources(const std::vector<void*>& handles) {
    return (__unsafe_unretained id<MTLResource> const*)(const void*)handles.data();
}

void MetalCommandRecorder::use_render_resources(
    const std::vector<void*>& resources, bool read_only) {
    use_render_resources(resources.data(), static_cast<u32>(resources.size()),
                         read_only);
}

void MetalCommandRecorder::use_render_resources(
    void* const* resources, u32 count, bool read_only) {
    if (count == 0 || resources == nullptr || m_render_encoder == nullptr) {
        return;
    }
    // Optional cumulative eligibility evidence. No counters/atomics run when
    // unset, and the first sixteen powers of two bound each worker's output.
    const bool diagnose = switches::graphics_metal::indirect_resource_access_diag.enabled();
    if (diagnose) {
        struct Counts { u64 draws{0}, read_only{0}, resources{0}, read_only_resources{0}; };
        static thread_local Counts counts;
        ++counts.draws;
        counts.read_only += read_only ? 1u : 0u;
        counts.resources += count;
        if (read_only) counts.read_only_resources += count;
        if (counts.draws <= 32768 && (counts.draws & (counts.draws - 1)) == 0) {
            std::fprintf(stderr, "[indirect-access] draws=%llu read_only=%llu "
                         "resources=%llu read_only_resources=%llu\n",
                         static_cast<unsigned long long>(counts.draws),
                         static_cast<unsigned long long>(counts.read_only),
                         static_cast<unsigned long long>(counts.resources),
                         static_cast<unsigned long long>(counts.read_only_resources));
        }
    }
    if (m_resource_encoder != m_render_encoder) {
        m_resource_usage.clear();
        m_resource_encoder = m_render_encoder;
        m_last_use_valid = false;
    }
    const unsigned need = read_only
        ? static_cast<unsigned>(MTLResourceUsageRead)
        : static_cast<unsigned>(MTLResourceUsageRead | MTLResourceUsageWrite);
    if (m_last_use_valid && m_last_use_need == need &&
        m_last_use.size() == count &&
        std::memcmp(m_last_use.data(), resources, count * sizeof(void*)) ==
            0) {
        return;
    }
    auto& fresh = m_fresh_resources;
    fresh.clear();
    for (u32 i = 0; i < count; ++i) {
        void* resource = resources[i];
        if (resource == nullptr) continue;
        const auto it = m_resource_usage.find(resource);
        const unsigned have = it == m_resource_usage.end() ? 0u : it->second;
        if ((have & need) == need) continue;
        if (it == m_resource_usage.end()) m_resource_usage.emplace(resource, need);
        else it->second = have | need;
        fresh.push_back(resource);
    }
    if (!fresh.empty()) {
        __unsafe_unretained id<MTLRenderCommandEncoder> const enc =
            (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
        // The frontend certifies the final typed shaders, never native
        // reflection. Unknown/generated/native stages keep the RW union.
        // Attachment access and object retention are independent of this
        // declaration for resources reached through argument buffers.
        if (frame_profile::enabled()) [[unlikely]] {
            frame_profile::add(frame_profile::Counter::ResidencyDecls, fresh.size());
        }
        [enc useResources:unretained_resources(fresh)
                    count:fresh.size()
                    usage:static_cast<MTLResourceUsage>(need)
                   stages:MTLRenderStageVertex | MTLRenderStageFragment |
                          MTLRenderStageObject | MTLRenderStageMesh];
    }
    // Every non-null entry is now declared at `need` on this encoder, so a
    // repeated draw can skip the map.
    m_last_use.assign(resources, resources + count);
    m_last_use_need = need;
    m_last_use_valid = true;
}

void MetalCommandRecorder::use_render_resident_log(
    const MetalResidentToken& token) {
    use_resident_log(token, m_render_encoder, true);
}

void MetalCommandRecorder::use_compute_resident_log(
    const MetalResidentToken& token) {
    use_resident_log(token, m_compute_encoder, false);
}

void MetalCommandRecorder::use_resident_log(const MetalResidentToken& token,
                                            void* encoder, bool render) {
    if (encoder == nullptr || token.log == nullptr || token.count == 0) return;
    if (m_log_encoder != encoder) {
        m_declared_logs.clear();
        m_log_encoder = encoder;
    }
    DeclaredLog& declared = m_declared_logs[token.log.get()];
    if (declared.log == nullptr) declared.log = token.log;
    // A token that asks for writes re-declares what was declared read-only.
    u32 from = declared.count;
    if (token.writable && !declared.writable) {
        from = 0;
        declared.writable = true;
    }
    if (from >= token.count) return;
    m_log_scratch.clear();
    token.log->read(from, token.count, m_log_scratch);
    declared.count = std::max(declared.count, token.count);
    if (m_log_scratch.empty()) return;
    if (frame_profile::enabled()) [[unlikely]] {
        frame_profile::add(frame_profile::Counter::ResidencyDecls, m_log_scratch.size());
    }
    const MTLResourceUsage usage =
        declared.writable ? (MTLResourceUsageRead | MTLResourceUsageWrite)
                          : MTLResourceUsageRead;
    // The log holds a reference to every handle for as long as the token
    // that names it.
    __unsafe_unretained id<MTLResource> const* list = unretained_resources(m_log_scratch);
    if (render) {
        [(__bridge id<MTLRenderCommandEncoder>)encoder
            useResources:list
                   count:m_log_scratch.size()
                   usage:usage
                  stages:MTLRenderStageVertex | MTLRenderStageFragment];
    } else {
        [(__bridge id<MTLComputeCommandEncoder>)encoder
            useResources:list
                   count:m_log_scratch.size()
                   usage:usage];
    }
}

void MetalCommandRecorder::use_compute_resources(
    const std::vector<void*>& resources, u32 read_count) {
    if (resources.empty()) return;
    if (frame_profile::enabled()) [[unlikely]] {
        frame_profile::add(frame_profile::Counter::ResidencyDecls, resources.size());
    }
    __unsafe_unretained id<MTLComputeCommandEncoder> const enc =
        (__bridge id<MTLComputeCommandEncoder>)m_compute_encoder;
    const usize split = std::min<usize>(read_count, resources.size());
    const auto declare = [&](usize first, usize last, MTLResourceUsage usage) {
        const u32 need = static_cast<u32>(usage);
        auto& fresh = m_fresh_resources;
        fresh.clear();
        for (usize i = first; i < last; ++i) {
            void* const resource = resources[i];
            if (resource == nullptr) continue;
            const auto bits = reinterpret_cast<uintptr_t>(resource);
            ComputeUse& use = m_compute_uses[((bits >> 4) ^ (bits >> 13)) % m_compute_uses.size()];
            if (use.resource != resource || use.encoder != m_compute_encoder_serial) {
                use = {resource, m_compute_encoder_serial, 0};
            }
            if ((use.usage & need) == need) continue;
            use.usage |= need;
            fresh.push_back(resource);
        }
        if (!fresh.empty()) [enc useResources:unretained_resources(fresh) count:fresh.size() usage:usage];
    };
    declare(0, split, MTLResourceUsageRead);
    // A resource also present as an SRV is upgraded by this later RW
    // declaration.
    declare(split, resources.size(), MTLResourceUsageRead | MTLResourceUsageWrite);
}

// =============================================================================
// Compute
// =============================================================================

void MetalCommandRecorder::begin_compute(bool concurrent) { open_compute_encoder(concurrent, nullptr); }

void MetalCommandRecorder::begin_vertex_compute(const MetalPassAccess& access) {
    open_compute_encoder(false, &access);
}

void MetalCommandRecorder::open_compute_encoder(bool concurrent, const MetalPassAccess* vertex) {
    end_active_encoder();
    id<MTLCommandBuffer> buf = (__bridge id<MTLCommandBuffer>)m_command_buffer;
    id<MTLComputeCommandEncoder> enc = nil;
    if (gpu_profile::enabled()) {
        enc = (__bridge_transfer id<MTLComputeCommandEncoder>)
            gpu_profile::begin_compute(m_profile, m_queue, m_command_buffer, concurrent);
    }
    if (enc != nil) {
        if (timestamp_samples::active()) timestamp_samples::note_unsampled(m_ts);
    } else {
        enc = (__bridge_transfer id<MTLComputeCommandEncoder>)timestamp_compute_encoder(concurrent);
    }
    if (enc == nil) {
        enc = [buf computeCommandEncoderWithDispatchType:concurrent ? MTLDispatchTypeConcurrent
                                                                    : MTLDispatchTypeSerial];
    }
    ++m_cb_encoders;
    if (frame_profile::enabled()) [[unlikely]] {
        frame_profile::add(frame_profile::Counter::ComputeEncoders);
    }
    m_compute_encoder = (__bridge_retained void*)enc;
    ++m_compute_encoder_serial;
    open_debug_groups(m_compute_encoder);
    ordering_encoder_began(m_compute_encoder, 1, vertex);
    VITREO_TRACE("[command] begin_compute enc=%p\n", m_compute_encoder);
}

void MetalCommandRecorder::end_compute() {
    m_declared_logs.clear();
    m_log_encoder = nullptr;
    if (m_compute_encoder) {
        if (m_profile) gpu_profile::end_stage_work(m_profile.get());
        close_debug_groups(m_compute_encoder);
        ordering_encoder_ending(m_compute_encoder, 1);
        id<MTLComputeCommandEncoder> enc =
            (__bridge_transfer id<MTLComputeCommandEncoder>)m_compute_encoder;
        [enc endEncoding];
        m_compute_encoder = nullptr;
        VITREO_TRACE("[command] end_compute\n");
    }
}

long MetalCommandRecorder::begin_compute_profile(
    void* pso, gpu_profile::ComputeDispatch kind, u64 work) {
    if (!gpu_profile::enabled()) return -1;
    id<MTLComputePipelineState> state = (__bridge id<MTLComputePipelineState>)pso;
    return gpu_profile::begin_dispatch(
        m_profile, m_queue, m_compute_encoder, state.label.UTF8String, kind, work);
}

void MetalCommandRecorder::end_compute_profile(long first) {
    gpu_profile::end_dispatch(m_profile.get(), m_compute_encoder, first);
}

void MetalCommandRecorder::memory_barrier_compute() {
    __unsafe_unretained id<MTLComputeCommandEncoder> const enc =
        (__bridge id<MTLComputeCommandEncoder>)m_compute_encoder;
    // Concurrent encoders complete prior dispatches and publish side effects.
    // Serial encoders already execute in dispatch order and ignore this API.
    [enc memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
}

void MetalCommandRecorder::set_compute_pipeline(void* pso) {
    __unsafe_unretained id<MTLComputeCommandEncoder> const enc =
        (__bridge id<MTLComputeCommandEncoder>)m_compute_encoder;
    __unsafe_unretained id<MTLComputePipelineState> const state =
        (__bridge id<MTLComputePipelineState>)pso;
    [enc setComputePipelineState:state];
    if (m_profile) gpu_profile::note_pipeline(m_profile.get(), state.label.UTF8String);
    if (gpu_watch::enabled()) {
        m_cb_summary.pipeline(pso);
    }
}

void MetalCommandRecorder::set_compute_buffer(void* buffer, usize offset, u32 index) {
    __unsafe_unretained id<MTLComputeCommandEncoder> const enc =
        (__bridge id<MTLComputeCommandEncoder>)m_compute_encoder;
    __unsafe_unretained id<MTLBuffer> const buf = (__bridge id<MTLBuffer>)buffer;
    [enc setBuffer:buf offset:offset atIndex:index];
}

void MetalCommandRecorder::set_compute_bytes(const void* data, usize length,
                                             u32 index) {
    if (data == nullptr || length == 0) return;
    __unsafe_unretained id<MTLComputeCommandEncoder> const enc =
        (__bridge id<MTLComputeCommandEncoder>)m_compute_encoder;
    [enc setBytes:data length:length atIndex:index];
}

void MetalCommandRecorder::set_compute_texture(void* texture, u32 index) {
    __unsafe_unretained id<MTLComputeCommandEncoder> const enc =
        (__bridge id<MTLComputeCommandEncoder>)m_compute_encoder;
    __unsafe_unretained id<MTLTexture> const tex = (__bridge id<MTLTexture>)texture;
    [enc setTexture:tex atIndex:index];
}

void MetalCommandRecorder::set_compute_sampler(void* sampler, u32 index) {
    __unsafe_unretained id<MTLComputeCommandEncoder> const enc =
        (__bridge id<MTLComputeCommandEncoder>)m_compute_encoder;
    __unsafe_unretained id<MTLSamplerState> const state = (__bridge id<MTLSamplerState>)sampler;
    [enc setSamplerState:state atIndex:index];
}

void MetalCommandRecorder::dispatch(u32 gx, u32 gy, u32 gz,
                                    u32 tx, u32 ty, u32 tz) {
    note_compute_writes();
    if (m_profile) gpu_profile::note_work(m_profile.get());
    __unsafe_unretained id<MTLComputeCommandEncoder> const enc =
        (__bridge id<MTLComputeCommandEncoder>)m_compute_encoder;
    MTLSize threadgroups = { gx, gy, gz };
    MTLSize threads_per = { tx, ty, tz };
    [enc dispatchThreadgroups:threadgroups threadsPerThreadgroup:threads_per];
}

void MetalCommandRecorder::dispatch_indirect(void* args_buffer,
                                             usize args_offset,
                                             u32 tx, u32 ty, u32 tz) {
    note_compute_writes();
    if (m_profile) gpu_profile::note_work(m_profile.get());
    __unsafe_unretained id<MTLComputeCommandEncoder> const enc =
        (__bridge id<MTLComputeCommandEncoder>)m_compute_encoder;
    __unsafe_unretained id<MTLBuffer> const args = (__bridge id<MTLBuffer>)args_buffer;
    // Threads-per-threadgroup stays a CPU-side value in both APIs: D3D takes it
    // from the compute shader's numthreads declaration, Metal from this
    // argument. Only the threadgroup *count* comes from the buffer.
    MTLSize threads_per = { tx, ty, tz };
    [enc dispatchThreadgroupsWithIndirectBuffer:args
                          indirectBufferOffset:args_offset
                         threadsPerThreadgroup:threads_per];
}

// =============================================================================
// Timeline events
// =============================================================================

void MetalCommandRecorder::signal_event(void* event, u64 value) {
    if (event == nullptr) return;
    // Metal orders an event against command-buffer boundaries, so the active
    // encoder has to close first or the signal could be observed before the work
    // it is meant to follow.
    end_active_encoder();
    id<MTLCommandBuffer> buf = (__bridge id<MTLCommandBuffer>)m_command_buffer;
    if (buf == nil) return;
    if (gpu_watch::enabled()) {
        char note[48];
        std::snprintf(note, sizeof(note), "signal:%p=%llu", event,
                      static_cast<unsigned long long>(value));
        m_cb_summary.note(note);
    }
    [buf encodeSignalEvent:(__bridge id<MTLEvent>)event value:value];
}

void MetalCommandRecorder::wait_for_event(void* event, u64 value) {
    if (event == nullptr) return;
    end_active_encoder();
    id<MTLCommandBuffer> buf = (__bridge id<MTLCommandBuffer>)m_command_buffer;
    if (buf == nil) return;
    if (gpu_watch::enabled()) {
        char note[48];
        std::snprintf(note, sizeof(note), "WAIT:%p=%llu", event,
                      static_cast<unsigned long long>(value));
        m_cb_summary.note(note);
        m_cb_waits.push_back({event, value});
    }
    [buf encodeWaitForEvent:(__bridge id<MTLEvent>)event value:value];
}

// =============================================================================
// Blit
// =============================================================================

void MetalCommandRecorder::ensure_blit_encoder() {
    if (!m_blit_encoder) {
        end_active_encoder();
        id<MTLCommandBuffer> buf = (__bridge id<MTLCommandBuffer>)m_command_buffer;
        id<MTLBlitCommandEncoder> enc = nil;
        if (gpu_profile::enabled()) {
            enc = (__bridge_transfer id<MTLBlitCommandEncoder>)
                gpu_profile::begin_blit(m_profile, m_queue, m_command_buffer);
        }
        if (enc != nil) {
            if (timestamp_samples::active()) timestamp_samples::note_unsampled(m_ts);
        } else {
            enc = (__bridge_transfer id<MTLBlitCommandEncoder>)timestamp_blit_encoder();
        }
        if (enc == nil) enc = [buf blitCommandEncoder];
        ++m_cb_encoders;
        if (frame_profile::enabled()) [[unlikely]] {
            frame_profile::add(frame_profile::Counter::BlitEncoders);
        }
        m_blit_encoder = (__bridge_retained void*)enc;
        open_debug_groups(m_blit_encoder);
        ordering_encoder_began(m_blit_encoder, 2);
        VITREO_TRACE("[command] blit encoder created enc=%p\n", m_blit_encoder);
    }
    note_compute_writes();  // whichever operation asked for it
}

/// A large texture copy's name in the GPU profile: its extent, and both
/// textures' format and usage. ShaderWrite (0x2) or PixelFormatView (0x10)
/// turns a texture's lossless compression off, so its every byte moves.
static void large_copy_label(char* out, usize size, id<MTLTexture> from, id<MTLTexture> to,
                             u32 width, u32 height) {
    std::snprintf(out, size, "copy-texture %ux%u f%lu/0x%lx > f%lu/0x%lx%s", width, height,
                  static_cast<unsigned long>(from.pixelFormat), static_cast<unsigned long>(from.usage),
                  static_cast<unsigned long>(to.pixelFormat), static_cast<unsigned long>(to.usage),
                  to.iosurface != nil ? " surface" : "");
}

/// Name one blit operation for the GPU profile: what it does and its size
/// class, so a pass of many small copies says which copies they are.
void MetalCommandRecorder::note_blit(const char* what, usize bytes) {
    if (!m_profile) return;
    const char* size = bytes == 0          ? ""
                       : bytes <= 256      ? " <=256B"
                       : bytes <= 4096     ? " <=4K"
                       : bytes <= 65536    ? " <=64K"
                       : bytes <= 1u << 20 ? " <=1M"
                                           : " >1M";
    char label[64];
    std::snprintf(label, sizeof(label), "%s%s", what, size);
    gpu_profile::note_pipeline(m_profile.get(), label);
    gpu_profile::note_work(m_profile.get());
}

void MetalCommandRecorder::blit_copy_buffer(void* src, usize src_off,
                                            void* dst, usize dst_off,
                                            usize size) {
    ensure_blit_encoder();
    note_blit("copy-buffer", size);
    __unsafe_unretained id<MTLBlitCommandEncoder> const enc =
        (__bridge id<MTLBlitCommandEncoder>)m_blit_encoder;
    __unsafe_unretained id<MTLBuffer> const src_buf = (__bridge id<MTLBuffer>)src;
    __unsafe_unretained id<MTLBuffer> const dst_buf = (__bridge id<MTLBuffer>)dst;
    [enc copyFromBuffer:src_buf sourceOffset:src_off
               toBuffer:dst_buf destinationOffset:dst_off size:size];
}

void MetalCommandRecorder::blit_fill_buffer(void* dst, usize offset,
                                            usize size, u8 value) {
    ensure_blit_encoder();
    note_blit("fill-buffer", size);
    __unsafe_unretained id<MTLBlitCommandEncoder> const enc =
        (__bridge id<MTLBlitCommandEncoder>)m_blit_encoder;
    [enc fillBuffer:(__bridge id<MTLBuffer>)dst
              range:NSMakeRange(offset, size)
              value:value];
}

void MetalCommandRecorder::blit_copy_buffer_to_texture(
    void* src, usize bytes_per_row, usize bytes_per_image, u32 width,
    u32 height, u32 depth, void* dst, u32 level, u32 slice, u32 x, u32 y,
    u32 z, u32 options, usize src_offset) {
    ensure_blit_encoder();
    note_blit("buffer-to-texture", bytes_per_image != 0 ? bytes_per_image * depth : bytes_per_row * height);
    __unsafe_unretained id<MTLBlitCommandEncoder> const enc =
        (__bridge id<MTLBlitCommandEncoder>)m_blit_encoder;
    [enc copyFromBuffer:(__bridge id<MTLBuffer>)src
            sourceOffset:src_offset
       sourceBytesPerRow:bytes_per_row
     sourceBytesPerImage:bytes_per_image
              sourceSize:MTLSizeMake(width, height, depth)
               toTexture:(__bridge id<MTLTexture>)dst
        destinationSlice:slice
        destinationLevel:level
       destinationOrigin:MTLOriginMake(x, y, z)
                 options:static_cast<MTLBlitOption>(options)];
}

void MetalCommandRecorder::blit_copy_texture(void* src, void* dst,
                                             u32 width, u32 height) {
    blit_copy_texture_region(src, 0, 0, dst, 0, 0, width, height);
}

void MetalCommandRecorder::resolve_msaa_texture(void* src, void* dst,
                                                u32 src_level, u32 src_slice,
                                                u32 dst_level, u32 dst_slice) {
    if (src == nullptr || dst == nullptr) return;
    ensure_begun();
    MTLRenderPassDescriptor* pass =
        [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = (__bridge id<MTLTexture>)src;
    pass.colorAttachments[0].level = src_level;
    pass.colorAttachments[0].slice = src_slice;
    pass.colorAttachments[0].resolveTexture = (__bridge id<MTLTexture>)dst;
    pass.colorAttachments[0].resolveLevel = dst_level;
    pass.colorAttachments[0].resolveSlice = dst_slice;
    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    // Keep the MSAA surface. MultisampleResolve-only leaves it undefined,
    // so the next frame's Load is black/magenta and UI alpha-blends into
    // a trail (an options window while the scene composite misses).
    pass.colorAttachments[0].storeAction =
        MTLStoreActionStoreAndMultisampleResolve;
    begin_render_pass((__bridge void*)pass);
    end_render_pass();
}

void MetalCommandRecorder::blit_copy_texture_region(void* src, u32 src_x,
                                                    u32 src_y, void* dst,
                                                    u32 dst_x, u32 dst_y,
                                                    u32 width, u32 height,
                                                    u32 src_level,
                                                    u32 src_slice,
                                                    u32 dst_level,
                                                    u32 dst_slice, u32 depth,
                                                    u32 src_z, u32 dst_z) {
    ensure_blit_encoder();
    __unsafe_unretained id<MTLBlitCommandEncoder> const enc =
        (__bridge id<MTLBlitCommandEncoder>)m_blit_encoder;
    __unsafe_unretained id<MTLTexture> const src_texture = (__bridge id<MTLTexture>)src;
    __unsafe_unretained id<MTLTexture> const dst_texture = (__bridge id<MTLTexture>)dst;
    if (m_profile) {
        if (usize{width} * height * 4 <= 1u << 20) {
            note_blit("copy-texture", usize{width} * height * 4);
        } else {
            char label[96];
            large_copy_label(label, sizeof(label), src_texture, dst_texture, width, height);
            gpu_profile::note_pipeline(m_profile.get(), label);
            gpu_profile::note_work(m_profile.get());
        }
    }
    [enc copyFromTexture:src_texture
             sourceSlice:src_slice
             sourceLevel:src_level
            sourceOrigin:MTLOriginMake(src_x, src_y, src_z)
              sourceSize:MTLSizeMake(width, height, depth == 0 ? 1 : depth)
               toTexture:dst_texture
        destinationSlice:dst_slice
        destinationLevel:dst_level
       destinationOrigin:MTLOriginMake(dst_x, dst_y, dst_z)];
}

void MetalCommandRecorder::blit_copy_texture_to_buffer(
    void* src, u32 level, u32 slice, u32 x, u32 y, u32 z, u32 width,
    u32 height, u32 depth, void* dst, usize bytes_per_row,
    usize bytes_per_image, usize dst_offset, u32 options) {
    ensure_blit_encoder();
    note_blit("texture-to-buffer", bytes_per_image * depth);
    __unsafe_unretained id<MTLBlitCommandEncoder> const enc =
        (__bridge id<MTLBlitCommandEncoder>)m_blit_encoder;
    [enc copyFromTexture:(__bridge id<MTLTexture>)src
                 sourceSlice:slice
                 sourceLevel:level
                sourceOrigin:MTLOriginMake(x, y, z)
                  sourceSize:MTLSizeMake(width, height, depth)
                    toBuffer:(__bridge id<MTLBuffer>)dst
           destinationOffset:dst_offset
      destinationBytesPerRow:bytes_per_row
    destinationBytesPerImage:bytes_per_image
                     options:static_cast<MTLBlitOption>(options)];
}

void MetalCommandRecorder::blit_generate_mipmaps(void* texture) {
    ensure_blit_encoder();
    note_blit("mipmaps", 0);
    __unsafe_unretained id<MTLBlitCommandEncoder> const enc =
        (__bridge id<MTLBlitCommandEncoder>)m_blit_encoder;
    __unsafe_unretained id<MTLTexture> const tex = (__bridge id<MTLTexture>)texture;
    [enc generateMipmapsForTexture:tex];
}

// =============================================================================
// Submit
// =============================================================================

void MetalCommandRecorder::commit() {
    void* retained = commit_retained();
    (void)(__bridge_transfer id<MTLCommandBuffer>)retained;
}

void* MetalCommandRecorder::commit_retained() {
    end_active_encoder();
    id<MTLCommandBuffer> buf =
        (__bridge_transfer id<MTLCommandBuffer>)m_command_buffer;
    m_command_buffer = nullptr;
    static const bool k_log_errors =
        std::getenv("VITREO_D3D11_DIAG") != nullptr ||
        switches::graphics_metal::metal_error_diag.enabled();
    if (k_log_errors) {
        [buf addCompletedHandler:^(id<MTLCommandBuffer> completed) {
          if (completed.status == MTLCommandBufferStatusError) {
              std::fprintf(
                  stderr, "[metal] command buffer failed: %s\n",
                  completed.error != nil
                      ? [[completed.error localizedDescription] UTF8String]
                      : "unknown Metal error");
          }
        }];
    }
    MetalResidency::instance().on_commit((__bridge void*)buf);
    gpu_profile::attach((__bridge void*)buf, std::move(m_profile));
    attach_timestamps((__bridge void*)buf);
    gpu_watch::track_and_commit((__bridge void*)buf,
                                std::exchange(m_cb_summary, {}),
                                std::exchange(m_cb_waits, {}));
    VITREO_TRACE("[command] committed\n");
    return (__bridge_retained void*)buf;
}

void MetalCommandRecorder::commit_with_handler(void (*on_complete)(u64),
                                               u64 token) {
    end_active_encoder();
    id<MTLCommandBuffer> buf =
        (__bridge_transfer id<MTLCommandBuffer>)m_command_buffer;
    m_command_buffer = nullptr;
    // A command buffer that errors discards every encoder it carries, so the
    // render target silently keeps its previous (often uninitialised)
    // contents. Report it instead of presenting the failure as a blank frame.
    static const bool k_log_errors =
        std::getenv("VITREO_D3D11_DIAG") != nullptr ||
        switches::graphics_metal::metal_error_diag.enabled();
    if (k_log_errors) {
        [buf addCompletedHandler:^(id<MTLCommandBuffer> completed) {
          if (completed.status == MTLCommandBufferStatusError) {
              std::fprintf(
                  stderr, "[metal] command buffer failed: %s\n",
                  completed.error != nil
                      ? [[completed.error localizedDescription] UTF8String]
                      : "unknown Metal error");
          }
        }];
    }
    // Before on_complete: a buffer's handlers run in the order they were added,
    // and whoever on_complete releases may read the timestamps.
    attach_timestamps((__bridge void*)buf);
    if (on_complete != nullptr) {
        [buf addCompletedHandler:^(id<MTLCommandBuffer>) {
            on_complete(token);
        }];
    }
    MetalResidency::instance().on_commit((__bridge void*)buf);
    gpu_profile::attach((__bridge void*)buf, std::move(m_profile));
    gpu_watch::track_and_commit((__bridge void*)buf,
                                std::exchange(m_cb_summary, {}),
                                std::exchange(m_cb_waits, {}));
    VITREO_TRACE("[command] committed with handler\n");
}

void MetalCommandRecorder::commit_with_end_time(
    void (*on_complete)(void*, double), void* context) {
    end_active_encoder();
    id<MTLCommandBuffer> buf =
        (__bridge_transfer id<MTLCommandBuffer>)m_command_buffer;
    m_command_buffer = nullptr;
    [buf addCompletedHandler:^(id<MTLCommandBuffer> completed) {
      on_complete(context, completed.GPUEndTime);
    }];
    MetalResidency::instance().on_commit((__bridge void*)buf);
    gpu_profile::attach((__bridge void*)buf, std::move(m_profile));
    attach_timestamps((__bridge void*)buf);
    gpu_watch::track_and_commit((__bridge void*)buf,
                                std::exchange(m_cb_summary, {}),
                                std::exchange(m_cb_waits, {}));
    VITREO_TRACE("[command] committed with end-time handler\n");
}

bool MetalCommandRecorder::bind_timestamp(
    const std::shared_ptr<MetalTimestampCell>& cell) {
    if (gpu_profile::enabled()) {
        // The profiler's samples take the encoders' one attachment. The end
        // of this command buffer is close enough beside it: ending the buffer
        // and the pass here would change what is being measured.
        begin();
        const std::shared_ptr<MetalTimestampCell> kept = cell;
        [(__bridge id<MTLCommandBuffer>)m_command_buffer
            addCompletedHandler:^(id<MTLCommandBuffer> completed) {
              kept->gpu_ns.store(
                  static_cast<u64>(std::llround(completed.GPUEndTime * 1e9)),
                  std::memory_order_relaxed);
              kept->done.store(true, std::memory_order_release);
            }];
        return true;
    }
    // Sampling starts with the first timestamp, whatever it binds to: the
    // encoders after it sample their ends.
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)m_queue;
    if (!timestamp_samples::activate((__bridge void*)queue.device)) return false;
    if (!m_expect_timestamps) {
        begin();
        timestamp_samples::bind_end(m_ts, cell);
        return true;
    }
    if (m_command_buffer == nullptr) return false;
    return timestamp_samples::bind(m_ts, cell);
}

void MetalCommandRecorder::note_unsampled_work() {
    if (timestamp_samples::active()) timestamp_samples::note_unsampled(m_ts);
}

bool MetalCommandRecorder::samples_encoder() {
    if (!timestamp_samples::active()) return false;
    // Encoders begun before the first timestamp sampled nothing.
    if (!m_expect_timestamps || (!m_ts && m_cb_encoders != 0)) timestamp_samples::note_unsampled(m_ts);
    return m_expect_timestamps;
}

void* MetalCommandRecorder::timestamp_render_encoder(void* descriptor) {
    if (!samples_encoder()) return nullptr;
    void* enc = timestamp_samples::begin_render(m_ts, m_command_buffer, descriptor);
    if (enc == nullptr) timestamp_samples::note_unsampled(m_ts);
    return enc;
}

void* MetalCommandRecorder::timestamp_compute_encoder(bool concurrent) {
    if (!samples_encoder()) return nullptr;
    void* enc = timestamp_samples::begin_compute(m_ts, m_command_buffer, concurrent);
    if (enc == nullptr) timestamp_samples::note_unsampled(m_ts);
    return enc;
}

void* MetalCommandRecorder::timestamp_blit_encoder() {
    if (!samples_encoder()) return nullptr;
    void* enc = timestamp_samples::begin_blit(m_ts, m_command_buffer);
    if (enc == nullptr) timestamp_samples::note_unsampled(m_ts);
    return enc;
}

void MetalCommandRecorder::attach_timestamps(void* command_buffer) {
    if (timestamp_samples::active()) {
        timestamp_samples::attach(command_buffer, std::move(m_ts));
    } else {
        m_ts.reset();
    }
    m_cb_encoders = 0;
}

void MetalCommandRecorder::commit_and_wait() {
    end_active_encoder();
    id<MTLCommandBuffer> buf =
        (__bridge_transfer id<MTLCommandBuffer>)m_command_buffer;
    MetalResidency::instance().on_commit((__bridge void*)buf);
    gpu_profile::attach((__bridge void*)buf, std::move(m_profile));
    attach_timestamps((__bridge void*)buf);
    gpu_watch::track_and_commit((__bridge void*)buf,
                                std::exchange(m_cb_summary, {}),
                                std::exchange(m_cb_waits, {}));
    [buf waitUntilCompleted];
    m_command_buffer = nullptr;
    VITREO_TRACE("[command] committed and waited\n");
}

// =============================================================================
// Explicit ordering
// =============================================================================

namespace {
constexpr MTLRenderStages kAllRenderStages =
    MTLRenderStageVertex | MTLRenderStageFragment | MTLRenderStageObject |
    MTLRenderStageMesh;
constexpr MTLRenderStages kVertexStages =
    MTLRenderStageVertex | MTLRenderStageObject | MTLRenderStageMesh;
/// Lists stay short: past this many a stage's encoders chain.
constexpr usize kMaxUnchained = 16;
}  // namespace

void* MetalCommandRecorder::take_fence() {
    if (!m_free_fences.empty()) {
        void* fence = m_free_fences.back();
        m_free_fences.pop_back();
        return fence;
    }
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)m_queue;
    id<MTLFence> fence = [queue.device newFence];
    return fence != nil ? (__bridge_retained void*)fence : nullptr;
}

std::shared_ptr<MetalCommandRecorder::StageFence>
MetalCommandRecorder::take_stage_fence(usize stage) {
    // MTLFence: a wait sees the last update encoded before it, so a fence no
    // list names can carry a new update at once.
    std::shared_ptr<StageFence> out(new StageFence, [this](StageFence* f) {
        if (f->fence != nullptr) m_free_fences.push_back(f->fence);
        delete f;
    });
    out->fence = take_fence();
    out->stage = stage;
    out->sequence = ++m_stage_sequence[stage];
    return out;
}

void MetalCommandRecorder::prune_stage_fences(StageFences& fences) {
    // The covering fence's encoder waited for the covered one, so it is the
    // later of the two: no pair covers each other.
    for (usize i = 0; i < fences.size();) {
        bool redundant = false;
        for (usize j = 0; j < fences.size() && !redundant; ++j) {
            if (i == j) continue;
            redundant = fences[i] == fences[j]
                ? j < i
                : fences[j]->covers[fences[i]->stage] >= fences[i]->sequence;
        }
        if (redundant) {
            fences.erase(fences.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

void MetalCommandRecorder::encode_stage_waits(void* encoder, int kind, usize stage,
                                              const StageFences& wanted, bool whole) {
    // A list names everything up to its last position only as a whole (vertex
    // stages do not chain), so what this stage covers grows after the loop.
    const auto before = m_stage_open[stage]->covers;
    auto& covers = m_stage_open[stage]->covers;
    for (const auto& f : wanted) {
        if (f == m_stage_open[0] || f == m_stage_open[1] || f == m_stage_open[2] ||
            before[f->stage] >= f->sequence) continue;
        id<MTLFence> fence = (__bridge id<MTLFence>)f->fence;
        if (kind == 0) {
            [(__bridge id<MTLRenderCommandEncoder>)encoder
                waitForFence:fence
                beforeStages:stage == 0 ? kVertexStages : MTLRenderStageFragment];
        } else if (kind == 1) {
            [(__bridge id<MTLComputeCommandEncoder>)encoder waitForFence:fence];
        } else {
            [(__bridge id<MTLBlitCommandEncoder>)encoder waitForFence:fence];
        }
        for (usize s = 0; s < kStageCount; ++s) covers[s] = std::max(covers[s], f->covers[s]);
        if (whole || f->stage != 0) covers[f->stage] = std::max(covers[f->stage], f->sequence);
    }
}

std::shared_ptr<MetalCommandRecorder::StageFence>
MetalCommandRecorder::recent_fence(usize stage, u64 need) const {
    if (need <= m_stage_complete[stage]) return nullptr;
    const StageFences& recent = m_stage_recent[stage];
    const auto at = std::lower_bound(recent.begin(), recent.end(), need,
                                     [](const auto& f, u64 sequence) { return f->sequence < sequence; });
    if (at != recent.end()) return *at;
    // The open encoder's own position hides the write before it: wait for
    // every encoder before this one.
    return recent.empty() ? nullptr : recent.back();
}

void MetalCommandRecorder::encode_vertex_waits(void* encoder, int kind, const MetalPassAccess& access) {
    StageFences single;
    if (m_vertex_compute) single.push_back(m_vertex_compute);
    if (access.exact) {
        if (auto f = recent_fence(kFragmentStage, std::max(access.fragment, m_stage_unknown[kFragmentStage]))) {
            single.push_back(std::move(f));
        }
        if (auto f = recent_fence(kComputeStage, std::max(access.compute, m_stage_unknown[kComputeStage]))) {
            single.push_back(std::move(f));
        }
    }
    encode_stage_waits(encoder, kind, 0, single, false);
    if (!access.exact) encode_stage_waits(encoder, kind, 0, m_stage_wait[0]);
}

void MetalCommandRecorder::add_vertex_access(const MetalPassAccess& access) {
    if (!m_stage_open[0]) return;
    const bool render = m_render_encoder != nullptr;
    encode_vertex_waits(render ? m_render_encoder : m_compute_encoder, render ? 0 : 1, access);
    m_open_exact = m_open_exact && access.exact;
    m_last_vertex_covers = m_stage_open[0]->covers;
    if (render) note_pass_writes(access);
}

void MetalCommandRecorder::stage_barrier(u32 before, u32 after) {
    if (!m_stage_ordering) {
        m_stage_ordering = true;
        static std::atomic<u64> queues{0};
        m_position_base = (queues.fetch_add(1, std::memory_order_relaxed) + 1) << GpuWriteMark::kQueueShift;
        // An encoder open now starts its fences late, with nothing to wait for.
        if (m_render_encoder != nullptr) {
            m_stage_open[0] = take_stage_fence(0);
            m_stage_open[1] = take_stage_fence(1);
            m_open_exact = false;
            note_pass_writes({});
        } else if (m_compute_encoder != nullptr || m_blit_encoder != nullptr) {
            m_stage_open[2] = take_stage_fence(2);
            m_stage_unknown[2] = m_stage_open[2]->sequence;
        }
    }
    // Work before the barrier in a stage it names, and what that stage was
    // itself made to wait for (a dependency chain, with no work between).
    StageFences& earlier = m_stage_earlier;
    for (usize s = 0; s < kStageCount; ++s) {
        if ((before >> s & 1u) == 0) continue;
        earlier.insert(earlier.end(), m_stage_done[s].begin(), m_stage_done[s].end());
        earlier.insert(earlier.end(), m_stage_wait[s].begin(), m_stage_wait[s].end());
        if (m_stage_open[s]) earlier.push_back(m_stage_open[s]);
    }
    if (earlier.empty()) return;
    prune_stage_fences(earlier);
    for (usize s = 0; s < kStageCount; ++s) {
        if ((after >> s & 1u) == 0) continue;
        auto& wait = m_stage_wait[s];
        wait.insert(wait.end(), earlier.begin(), earlier.end());
        prune_stage_fences(wait);
    }
    // A fence nothing names is free for a new update (take_stage_fence).
    earlier.clear();
    // Every fence but the open encoder's own was updated by an encoder that
    // ended before it began, so a wait in it cannot deadlock.
    if (m_render_encoder != nullptr) {
        if ((before >> kFragmentStage & 1u) != 0 && (after & 1u) != 0) m_vertex_barrier_in_pass = true;
        for (usize s = 0; s < 2; ++s) {
            // What an exact vertex side reads it has waited for by itself.
            if ((after >> s & 1u) == 0 || (s == 0 && m_open_exact)) continue;
            encode_stage_waits(m_render_encoder, 0, s, m_stage_wait[s]);
        }
        m_last_vertex_covers = m_stage_open[0]->covers;
    } else if (m_stage_open[2] && (after >> 2 & 1u) != 0) {
        const auto& open = m_stage_open[2];
        for (const auto& f : m_stage_wait[2]) {
            if (f == open || open->covers[f->stage] >= f->sequence) continue;
            end_active_encoder();
            break;
        }
    }
}

void MetalCommandRecorder::ordering_encoder_began(void* encoder, int kind, const MetalPassAccess* vertex) {
    if (m_stage_ordering && encoder != nullptr) {
        // A render encoder has stages 0 and 1, begin_vertex_compute's only 0.
        const usize first = vertex != nullptr ? 0 : 2;
        const usize last = vertex == nullptr ? 2 : kind == 0 ? 1 : 0;
        for (usize s = first; s <= last; ++s) m_stage_open[s] = take_stage_fence(s);
        if (vertex != nullptr) {
            m_open_exact = vertex->exact;
            m_vertex_barrier_in_pass = false;
            encode_vertex_waits(encoder, kind, *vertex);
            if (m_stage_done[0].size() > kMaxUnchained) encode_stage_waits(encoder, kind, 0, m_stage_done[0]);
            m_last_vertex_covers = m_stage_open[0]->covers;
        }
        if (last != 0) {
            // A fragment stage runs after its own encoder's vertex stage.
            if (kind == 0) m_stage_open[1]->covers = m_stage_open[0]->covers;
            // The stage before it first: it covers most of what barriers name.
            encode_stage_waits(encoder, kind, last, m_stage_done[last]);
            encode_stage_waits(encoder, kind, last, m_stage_wait[last]);
        }
        if (kind == 0) {
            // Its fragment stage follows its vertex stage, and the fragment
            // stages before it (chained above), each after its own.
            m_stage_open[1]->covers[0] = m_stage_open[0]->sequence;
            note_pass_writes(*vertex);
        } else if (vertex != nullptr) {
            m_vertex_compute = m_stage_open[0];
        }
    }
    if (!m_ordering || encoder == nullptr) return;
    if (kind == 0 && m_wait_fragment_only) {
        // After a fragment-only barrier: its fences gate the fragment stage;
        // the vertex side waits for the last all-stage barrier's.
        id<MTLRenderCommandEncoder> render =
            (__bridge id<MTLRenderCommandEncoder>)encoder;
        constexpr MTLRenderStages kVertexSide = MTLRenderStageVertex |
            MTLRenderStageObject | MTLRenderStageMesh;
        for (void* handle : m_wait_fences) {
            [render waitForFence:(__bridge id<MTLFence>)handle
                    beforeStages:MTLRenderStageFragment];
        }
        for (void* handle : m_vertex_wait_fences) {
            [render waitForFence:(__bridge id<MTLFence>)handle
                    beforeStages:kVertexSide];
        }
        m_open_fence = take_fence();
        m_open_fence_sealed = false;
        return;
    }
    for (void* handle : m_wait_fences) {
        id<MTLFence> fence = (__bridge id<MTLFence>)handle;
        if (kind == 0) {
            [(__bridge id<MTLRenderCommandEncoder>)encoder
                waitForFence:fence beforeStages:kAllRenderStages];
        } else if (kind == 1) {
            [(__bridge id<MTLComputeCommandEncoder>)encoder waitForFence:fence];
        } else {
            [(__bridge id<MTLBlitCommandEncoder>)encoder waitForFence:fence];
        }
    }
    m_open_fence = take_fence();
    m_open_fence_sealed = false;
}

void MetalCommandRecorder::ordering_encoder_ending(void* encoder, int kind) {
    for (usize s = 0; s < kStageCount; ++s) {
        if (!m_stage_open[s]) continue;
        if (encoder != nullptr) {
            id<MTLFence> fence = (__bridge id<MTLFence>)m_stage_open[s]->fence;
            if (kind == 0) {
                [(__bridge id<MTLRenderCommandEncoder>)encoder
                    updateFence:fence
                    afterStages:s == 0 ? kVertexStages : MTLRenderStageFragment];
            } else if (kind == 1) {
                [(__bridge id<MTLComputeCommandEncoder>)encoder updateFence:fence];
            } else {
                [(__bridge id<MTLBlitCommandEncoder>)encoder updateFence:fence];
            }
            m_stage_done[s].push_back(m_stage_open[s]);
            prune_stage_fences(m_stage_done[s]);
            if (s != 0) {
                StageFences& recent = m_stage_recent[s];
                if (recent.size() == kRecentFences) recent.erase(recent.begin());
                recent.push_back(m_stage_open[s]);
            }
        }
        m_stage_open[s].reset();
    }
    if (m_open_fence == nullptr) return;
    void* const handle = m_open_fence;
    m_open_fence = nullptr;
    if (encoder == nullptr) {
        m_free_fences.push_back(handle);
        return;
    }
    id<MTLFence> fence = (__bridge id<MTLFence>)handle;
    if (kind == 0) {
        [(__bridge id<MTLRenderCommandEncoder>)encoder
            updateFence:fence afterStages:kAllRenderStages];
    } else if (kind == 1) {
        [(__bridge id<MTLComputeCommandEncoder>)encoder updateFence:fence];
    } else {
        [(__bridge id<MTLBlitCommandEncoder>)encoder updateFence:fence];
    }
    // A sealed fence is already among the ones later encoders wait for.
    if (!m_open_fence_sealed) m_group_fences.push_back(handle);
    m_open_fence_sealed = false;
}

bool MetalCommandRecorder::ordering_barrier_closes_open() const noexcept {
    return m_ordering && m_render_encoder != nullptr && !m_group_fences.empty();
}

bool MetalCommandRecorder::ordering_wait_in_render(bool fragment_only) {
    if (m_render_encoder == nullptr || m_group_fences.empty()) return false;
    // Every fence in m_group_fences was updated by an encoder that ended
    // before this one began, so the wait cannot deadlock. A render encoder
    // may evaluate a wait at its start (Metal moves fence waits of a pass to
    // its beginning on tile-based GPUs); that only orders more, never less.
    static const bool stage_fences =
        switches::graphics_metal::metal_stage_fences.enabled();
    const MTLRenderStages stages = fragment_only && stage_fences
        ? MTLRenderStageFragment : kAllRenderStages;
    id<MTLRenderCommandEncoder> render =
        (__bridge id<MTLRenderCommandEncoder>)m_render_encoder;
    for (void* handle : m_group_fences) {
        [render waitForFence:(__bridge id<MTLFence>)handle beforeStages:stages];
    }
    return true;
}

void MetalCommandRecorder::release_fences(std::vector<void*>& fences) {
    const auto named = [&](void* f) {
        return std::find(m_wait_fences.begin(), m_wait_fences.end(), f) !=
                   m_wait_fences.end() ||
               std::find(m_vertex_wait_fences.begin(),
                         m_vertex_wait_fences.end(), f) !=
                   m_vertex_wait_fences.end() ||
               std::find(m_group_fences.begin(), m_group_fences.end(), f) !=
                   m_group_fences.end() ||
               f == m_open_fence;
    };
    for (void* f : fences) {
        if (!named(f)) m_free_fences.push_back(f);
    }
    fences.clear();
}

void MetalCommandRecorder::ordering_barrier(bool fragment_only) {
    static const bool stage_fences =
        switches::graphics_metal::metal_stage_fences.enabled();
    if (!stage_fences) fragment_only = false;
    if (!m_ordering) {
        // The first barrier: encoders from here on carry fences. One open
        // now starts its fence late, with nothing to wait for.
        m_ordering = true;
        if (void* open = active_encoder(); open != nullptr) {
            m_open_fence = take_fence();
            m_open_fence_sealed = false;
        }
    }
    // An open compute or blit encoder that began after other encoders of
    // this group cannot see their writes: it ends here.
    if ((m_compute_encoder != nullptr || m_blit_encoder != nullptr) &&
        !m_group_fences.empty()) {
        end_active_encoder();
    }
    // Nothing began since the last barrier: nothing new to order. An
    // all-stage barrier still widens a fragment-only wait to every stage.
    if (m_group_fences.empty() &&
        (m_open_fence == nullptr || m_open_fence_sealed)) {
        if (!fragment_only && m_wait_fragment_only) {
            std::vector<void*> old;
            old.swap(m_vertex_wait_fences);
            m_vertex_wait_fences = m_wait_fences;
            m_wait_fragment_only = false;
            release_fences(old);
        }
        return;
    }
    std::vector<void*> old_wait;
    old_wait.swap(m_wait_fences);
    m_wait_fences.swap(m_group_fences);
    m_group_fences.clear();
    if (m_open_fence != nullptr) {
        // Its update, encoded as it ends, precedes every later wait.
        m_wait_fences.push_back(m_open_fence);
        m_open_fence_sealed = true;
    }
    std::vector<void*> old_vertex;
    if (fragment_only) {
        // Vertex-side consumers were ordered by the barriers before this
        // one: they keep waiting for what the last all-stage barrier named
        // (whose encoders waited, in turn, for everything before them).
        // After an all-stage barrier that is old_wait itself.
        if (!m_wait_fragment_only) {
            old_vertex.swap(m_vertex_wait_fences);
            m_vertex_wait_fences = old_wait;
        }
        m_wait_fragment_only = true;
    } else {
        old_vertex.swap(m_vertex_wait_fences);
        m_vertex_wait_fences = m_wait_fences;
        m_wait_fragment_only = false;
    }
    release_fences(old_wait);
    release_fences(old_vertex);
}

void MetalCommandRecorder::ordering_full_barrier() {
    if (!m_ordering && !m_stage_ordering) return;
    end_active_encoder();
    begin();
    id<MTLCommandBuffer> buf = (__bridge id<MTLCommandBuffer>)m_command_buffer;
    if (m_order_event == nullptr) {
        id<MTLEvent> event = [buf.device newEvent];
        if (event == nil) return;
        m_order_event = (__bridge_retained void*)event;
    }
    id<MTLEvent> event = (__bridge id<MTLEvent>)m_order_event;
    ++m_order_event_value;
    [buf encodeSignalEvent:event value:m_order_event_value];
    [buf encodeWaitForEvent:event value:m_order_event_value];
    // Everything before the wait is complete after it.
    for (usize s = 0; s < kStageCount; ++s) {
        m_stage_done[s].clear();
        m_stage_wait[s].clear();
        m_stage_recent[s].clear();
        m_stage_complete[s] = m_stage_sequence[s];
    }
    m_vertex_compute.reset();
    std::vector<void*> released;
    released.swap(m_wait_fences);
    released.insert(released.end(), m_group_fences.begin(),
                    m_group_fences.end());
    released.insert(released.end(), m_vertex_wait_fences.begin(),
                    m_vertex_wait_fences.end());
    m_group_fences.clear();
    m_vertex_wait_fences.clear();
    m_wait_fragment_only = false;
    std::sort(released.begin(), released.end());
    released.erase(std::unique(released.begin(), released.end()),
                   released.end());
    release_fences(released);
}

// =============================================================================
// Internal
// =============================================================================

void MetalCommandRecorder::end_active_encoder() {
    m_declared_logs.clear();
    m_log_encoder = nullptr;
    if (m_render_encoder) {
        close_debug_groups(m_render_encoder);
        ordering_encoder_ending(m_render_encoder, 0);
        if (m_profile) gpu_profile::end_render(m_profile.get(), m_render_encoder);
        id<MTLRenderCommandEncoder> enc =
            (__bridge_transfer id<MTLRenderCommandEncoder>)m_render_encoder;
        [enc endEncoding];
        m_render_encoder = nullptr;
    }
    if (m_compute_encoder) {
        end_compute();
    }
    if (m_blit_encoder) {
        if (m_profile) gpu_profile::end_stage_work(m_profile.get());
        close_debug_groups(m_blit_encoder);
        ordering_encoder_ending(m_blit_encoder, 2);
        id<MTLBlitCommandEncoder> enc =
            (__bridge_transfer id<MTLBlitCommandEncoder>)m_blit_encoder;
        [enc endEncoding];
        m_blit_encoder = nullptr;
    }
}

// =============================================================================
// Debug markers
// =============================================================================

namespace {

/// A debug label as an NSString; invalid UTF-8 (never produced by the D3D
/// frontend's UTF-16 conversion) becomes an empty label rather than nil.
NSString* debug_label(const std::string& label) {
    NSString* text = [NSString stringWithUTF8String:label.c_str()];
    return text != nil ? text : @"";
}

}  // namespace

void MetalCommandRecorder::open_debug_groups(void* encoder) {
    m_encoder_debug_depth = 0;
    if (encoder == nullptr) return;
    id<MTLCommandEncoder> enc = (__bridge id<MTLCommandEncoder>)encoder;
    for (const std::string& label : m_debug_groups) {
        [enc pushDebugGroup:debug_label(label)];
    }
    m_encoder_debug_depth = m_debug_groups.size();
}

void MetalCommandRecorder::close_debug_groups(void* encoder) {
    if (encoder != nullptr) {
        id<MTLCommandEncoder> enc = (__bridge id<MTLCommandEncoder>)encoder;
        for (usize i = 0; i < m_encoder_debug_depth; ++i) [enc popDebugGroup];
    }
    m_encoder_debug_depth = 0;
}

void MetalCommandRecorder::push_debug_group(const std::string& label) {
    if (m_debug_groups.size() >= kMaxDebugGroups) {
        ++m_debug_overflow;
        return;
    }
    m_debug_groups.push_back(label);
    if (void* encoder = active_encoder()) {
        [(__bridge id<MTLCommandEncoder>)encoder pushDebugGroup:
            debug_label(label)];
        ++m_encoder_debug_depth;
    }
}

void MetalCommandRecorder::pop_debug_group() {
    if (m_debug_overflow > 0) {
        --m_debug_overflow;
        return;
    }
    if (m_debug_groups.empty()) return;
    m_debug_groups.pop_back();
    void* encoder = active_encoder();
    if (encoder != nullptr && m_encoder_debug_depth > 0) {
        [(__bridge id<MTLCommandEncoder>)encoder popDebugGroup];
        --m_encoder_debug_depth;
    }
}

void MetalCommandRecorder::insert_debug_signpost(const std::string& label) {
    if (void* encoder = active_encoder()) {
        [(__bridge id<MTLCommandEncoder>)encoder insertDebugSignpost:
            debug_label(label)];
        return;
    }
    // Between encoders the command buffer takes groups, not signposts.
    ensure_begun();
    id<MTLCommandBuffer> buf = (__bridge id<MTLCommandBuffer>)m_command_buffer;
    [buf pushDebugGroup:debug_label(label)];
    [buf popDebugGroup];
}

} // namespace vitreo::graphics
