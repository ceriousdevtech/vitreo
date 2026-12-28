// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_submit_queue_encode.mm
/// @brief The list encoder: encode_draws, compute and encoder flushing.

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CoreFoundation/CoreFoundation.h>
#import <objc/runtime.h>
#import <pthread.h>

#include <cmath>
#include "graphics/metal/graphics_metal_switches.hpp"
#include "core/base/graphics_shared_switches.hpp"
#include "graphics/common/frame_profile.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_submit_queue_internal.hpp"
#include "graphics/metal/metal_tiled.hpp"
#include "graphics/metal/metal_shared_resource.hpp"
#include "graphics/metal/metal_command.hpp"
#include "graphics/metal/metal_gpu_profile.hpp"
#include "graphics/metal/metal_backend_pipeline.hpp"
#include "graphics/metal/metal_timestamp_samples.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_residency.hpp"
#include "graphics/metal/metal_swapchain.hpp"
#include "graphics/metal/metal_texture.hpp"
#include "graphics/metal/metal_internal_pipeline.hpp"

#include <vitreo/ab_cycle.hpp>
#include <vitreo/present_cpu.hpp>
#include "graphics/contracts/delta_record.hpp"
#include "graphics/contracts/slim_record.hpp"


#include <algorithm>
#include <atomic>
#include <bit>
#include <string>
#include <vector>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <thread>
#include <utility>

namespace vitreo::graphics {

namespace {
constexpr u32 kMaxEncodersPerCommit = 256;

}  // namespace

/// VITREO_D3D12_PROFILE: the label of the op a preclamp scan stopped at
/// (static strings, note_internal).
const char* MetalSubmitQueue::preclamp_stop_label(OpKind kind) {
    using K = OpKind;
    switch (kind) {
    case K::BeginPass: return "preclamp-stop:BeginPass";
    case K::Draw: return "preclamp-stop:Draw";
    case K::DrawRun: return "preclamp-stop:DrawRun";
    case K::Resolve: return "preclamp-stop:Resolve";
    case K::CopyBuffer: return "preclamp-stop:CopyBuffer";
    case K::Compute: return "preclamp-stop:Compute";
    case K::Timestamp: return "preclamp-stop:Timestamp";
    case K::AttachmentBarrier: return "preclamp-stop:AttachmentBarrier";
    case K::OrderingBarrier: return "preclamp-stop:OrderingBarrier";
    case K::StageBarrier: return "preclamp-stop:StageBarrier";
    case K::SignalFence: return "preclamp-stop:SignalFence";
    case K::WaitFence: return "preclamp-stop:WaitFence";
    default: return "preclamp-stop:other-op";
    }
}

/// VITREO_D3D12_PROFILE: the label of an in-pass index-clamp miss whose
/// shadow an op of @p kind made stale (static strings, note_internal).
const char* MetalSubmitQueue::clamp_miss_label(OpKind kind) {
    using K = OpKind;
    switch (kind) {
    case K::Resolve: return "clamp-miss:stale:Resolve";
    case K::BlitRegion: return "clamp-miss:stale:BlitRegion";
    case K::CopyBuffer: return "clamp-miss:stale:CopyBuffer";
    case K::FillBuffer: return "clamp-miss:stale:FillBuffer";
    case K::UploadTexture: return "clamp-miss:stale:UploadTexture";
    case K::DownloadTexture: return "clamp-miss:stale:DownloadTexture";
    case K::GenerateMips: return "clamp-miss:stale:GenerateMips";
    case K::Compute: return "clamp-miss:stale:Compute";
    case K::Present: return "clamp-miss:stale:Present";
    case K::SignalFence: return "clamp-miss:stale:SignalFence";
    case K::WaitFence: return "clamp-miss:stale:WaitFence";
    case K::Timestamp: return "clamp-miss:stale:Timestamp";
    case K::TileMapping: return "clamp-miss:stale:TileMapping";
    case K::TiledBarrier: return "clamp-miss:stale:TiledBarrier";
    case K::AttachmentBarrier: return "clamp-miss:stale:AttachmentBarrier";
    case K::OrderingBarrier: return "clamp-miss:stale:OrderingBarrier";
    case K::StageBarrier: return "clamp-miss:stale:StageBarrier";
    case K::Encode: return "clamp-miss:stale:Encode";
    default: return "clamp-miss:stale:other-op";
    }
}

namespace {

bool compute_batch_enabled() {
    const bool enabled = switches::graphics_metal::metal_compute_batch.enabled();
    return enabled && !gpu_watch_split() &&
           !(gpu_profile::enabled() && switches::graphics_metal::gpu_profile_dispatch.enabled());
}

/// The slots a dispatch binds, one bit each: `direct` its buffers, `tables`
/// its descriptor tables (by set), `buffers` all of the encoder's buffer
/// indices it fills from any source.
struct ComputeSlots {
    u64 buffers{0};
    u32 direct{0}, tables{0}, textures{0}, samplers{0};
};

template <usize N>
[[nodiscard]] u32 bound_slots(const std::array<void*, N>& handles) {
    static_assert(N <= 32);
    u32 bits = 0;
    for (u32 i = 0; i < N; ++i) bits |= u32{handles[i] != nullptr} << i;
    return bits;
}

[[nodiscard]] ComputeSlots compute_slots(const CsCompute& compute) {
    static_assert(BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + BACKEND_MAX_DESCRIPTOR_SETS <= 64 &&
                  BACKEND_INLINE_CONSTANT_BUFFER_INDEX < 64);
    ComputeSlots slots;
    slots.direct = bound_slots(compute.buffers);
    slots.tables = bound_slots(compute.descriptor_tables);
    slots.textures = bound_slots(compute.textures);
    slots.samplers = bound_slots(compute.samplers);
    slots.buffers = u64{slots.direct} | u64{slots.tables} << BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE |
                    u64{!compute.constants.empty()} << BACKEND_INLINE_CONSTANT_BUFFER_INDEX;
    return slots;
}

template <typename Bits, typename Visit>
void for_each_slot(Bits bits, Visit&& visit) {
    for (; bits != 0; bits &= bits - 1) visit(static_cast<u32>(std::countr_zero(bits)));
}

void note_compute_batch(bool reused) {
    const bool diagnose = switches::graphics_metal::compute_batch_diag.enabled();
    if (!diagnose) return;
    struct Counts { u64 dispatches{0}, reused{0}; };
    static thread_local Counts counts;
    ++counts.dispatches;
    counts.reused += reused ? 1u : 0u;
    if (counts.dispatches <= 32768 &&
        (counts.dispatches & (counts.dispatches - 1)) == 0) {
        std::fprintf(stderr, "[compute-batch] dispatches=%llu reused_dispatches=%llu encoder_starts=%llu\n",
                     static_cast<unsigned long long>(counts.dispatches),
                     static_cast<unsigned long long>(counts.reused),
                     static_cast<unsigned long long>(counts.dispatches - counts.reused));
    }
}

void note_attachment_barrier(bool scoped, bool closed, bool preserved) {
    const bool diagnose = switches::graphics_metal::attachment_barrier_diag.enabled();
    if (!diagnose) return;
    struct Counts { u64 total{0}, scoped{0}, closed{0}, preserved{0}; };
    static thread_local Counts counts;
    ++counts.total;
    counts.scoped += scoped ? 1u : 0u;
    counts.closed += closed ? 1u : 0u;
    counts.preserved += preserved ? 1u : 0u;
    if (counts.total <= 32768 && (counts.total & (counts.total - 1)) == 0) {
        std::fprintf(stderr, "[attachment-barrier] total=%llu scoped=%llu closed=%llu preserved=%llu\n",
                     static_cast<unsigned long long>(counts.total),
                     static_cast<unsigned long long>(counts.scoped),
                     static_cast<unsigned long long>(counts.closed),
                     static_cast<unsigned long long>(counts.preserved));
    }
}

/// attachment_transition: whether @p attachment is the texture @p scope_root
/// names, a view of it, or a texture over the same buffer or IOSurface (a
/// second texture of one linear allocation is not a parentTexture view).
bool attachment_is_scope(void* attachment, const void* scope_root) {
    if (attachment == nullptr) return false;
    void* root = texture_root(attachment);
    if (root == nullptr || root == scope_root) return true;
    id<MTLTexture> a = (__bridge id<MTLTexture>)root;
    id<MTLTexture> b = (__bridge id<MTLTexture>)scope_root;
    if (a.buffer != nil && a.buffer == b.buffer) return true;
    return a.iosurface != nullptr && a.iosurface == b.iosurface;
}

}  // namespace

bool attachment_may_alias_scope(void* attachment, const void* scope_root) {
    if (attachment == nullptr) return false;
    void* root = texture_root(attachment);
    if (root == nullptr || root == scope_root) return true;
    id<MTLTexture> a = (__bridge id<MTLTexture>)root;
    id<MTLTexture> b = (__bridge id<MTLTexture>)scope_root;
    const auto uncertain = [](id<MTLTexture> texture) {
        return texture.storageMode != MTLStorageModePrivate ||
               ![texture respondsToSelector:@selector(isSparse)] || texture.isSparse ||
               texture.buffer != nil || texture.iosurface != nullptr;
    };
    if (uncertain(a) || uncertain(b)) return true;
    const u64 a_size = a.allocatedSize, b_size = b.allocatedSize;
    if (a_size == 0 || b_size == 0) return true;
    // Distinct private heaps (including an independent non-heap allocation)
    // do not share storage. A known standalone scope aliases only its views.
    if (b.heap == nil || a.heap != b.heap) return false;
    if (b.heap.type != MTLHeapTypePlacement) return true;
    const u64 a_offset = a.heapOffset, b_offset = b.heapOffset;
    if (a_offset > UINT64_MAX - a_size || b_offset > UINT64_MAX - b_size)
        return true;
    return a_offset < b_offset + b_size && b_offset < a_offset + a_size;
}

namespace {

/// Copies and fills of at most this many bytes run as a dispatch in an open
/// compute encoder (fold_buffer_blit) instead of a blit encoder of their own.
constexpr usize kFoldBlitMaxBytes = 64u * 1024u;

struct FoldKernels {
    id<MTLComputePipelineState> copy;
    id<MTLComputePipelineState> fill;
};

/// vitreo:fold_copy_bytes / vitreo:fold_fill_bytes; nil if Metal refused.
const FoldKernels& fold_kernels() {
    static const FoldKernels kernels = [] {
        FoldKernels k{};
        id<MTLDevice> device =
            (__bridge id<MTLDevice>)MetalDevice::instance().device_ptr();
        if (device == nil) return k;
        static constexpr const char* source = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct FoldArgs { ulong src; ulong dst; ulong bytes; uint value; uint pad; };
kernel void fold_copy_bytes(constant FoldArgs& a [[buffer(0)]],
                            const device uchar* src [[buffer(1)]],
                            device uchar* dst [[buffer(2)]],
                            uint i [[thread_position_in_grid]],
                            uint n [[threads_per_grid]]) {
    for (ulong b = i; b < a.bytes; b += n) dst[a.dst + b] = src[a.src + b];
}
kernel void fold_fill_bytes(constant FoldArgs& a [[buffer(0)]],
                            device uchar* dst [[buffer(2)]],
                            uint i [[thread_position_in_grid]],
                            uint n [[threads_per_grid]]) {
    for (ulong b = i; b < a.bytes; b += n) dst[a.dst + b] = uchar(a.value);
}
)MSL";
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@(source)
                                                      options:nil
                                                        error:&error];
        if (library == nil) return k;
        k.copy = new_internal_compute_pipeline(
            device, [library newFunctionWithName:@"fold_copy_bytes"], &error);
        k.fill = new_internal_compute_pipeline(
            device, [library newFunctionWithName:@"fold_fill_bytes"], &error);
        return k;
    }();
    return kernels;
}

}  // namespace

bool MetalSubmitQueue::fold_buffer_blit(const Op& op) {
    static const bool enabled =
        switches::graphics_metal::metal_fold_blits.enabled();
    if (!enabled || !m_recorder || !m_recorder->has_open_compute()) {
        return false;
    }
    const bool copy = op.kind == OpKind::CopyBuffer;
    if ((!copy && op.kind != OpKind::FillBuffer) || op.blit_dst == nullptr ||
        op.blit_size == 0 || op.blit_size > kFoldBlitMaxBytes ||
        (copy && op.blit_src == nullptr)) {
        return false;
    }
    const FoldKernels& k = fold_kernels();
    id<MTLComputePipelineState> pipeline = copy ? k.copy : k.fill;
    if (pipeline == nil) return false;
    struct {
        u64 src, dst, bytes;
        u32 value, pad;
    } args{copy ? op.blit_src_offset : 0, op.blit_dst_offset, op.blit_size,
           op.fill_value, 0};
    const MarkedWrites marked(*this, op.access);
    // Ordered after the dispatches before it and before the ones after it,
    // as a blit encoder between them was (serial or concurrent encoder).
    m_recorder->memory_barrier_compute();
    m_recorder->set_compute_pipeline((__bridge void*)pipeline);
    m_recorder->set_compute_bytes(&args, sizeof(args), 0);
    if (copy) m_recorder->set_compute_buffer(op.blit_src, 0, 1);
    m_recorder->set_compute_buffer(op.blit_dst, 0, 2);
    const u32 threads = static_cast<u32>(
        std::min<usize>((op.blit_size + 3u) / 4u, 4096u));
    m_recorder->dispatch((threads + 63u) / 64u, 1, 1, 64, 1, 1);
    m_recorder->memory_barrier_compute();
    // Leave no binding of ours behind: encode_compute rebinds only what the
    // next dispatch names and unbinds only what the previous one named.
    m_recorder->set_compute_buffer(nullptr, 0, 0);
    m_recorder->set_compute_buffer(nullptr, 0, 1);
    m_recorder->set_compute_buffer(nullptr, 0, 2);
    m_folded_blits.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool MetalSubmitQueue::encode_compute(const CsCompute& compute,
                                     const CsCompute* previous, bool keep) {
    const bool barrier_pending = m_compute_barrier_pending;
    m_compute_barrier_pending = false;
    // Null too for one built in the background and refused by Metal.
    void* const pipeline = m_recorder ? metal_pipeline_state_of(compute.pipeline) : nullptr;
    if (pipeline == nullptr) {
        if (m_recorder && previous) m_recorder->end_compute();
        return false;
    }
    const ComputeSlots slots = compute_slots(compute);
    if (previous == nullptr) {
        close_open_pass();
        m_recorder->ensure_begun();
        // A batch that opens with an explicitly ordered dispatch runs
        // concurrent: D3D12 orders dispatches only at its barriers. So does
        // one that opens with a group of independent dispatches.
        const bool concurrent =
            (compute.explicit_order || compute.independent_group != 0) &&
            switches::graphics_metal::metal_concurrent_compute.enabled();
        m_recorder->begin_compute(concurrent);
        if (concurrent) {
            m_concurrent_compute_encoders.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        // Ordered after the dispatch before it (a serial encoder already is,
        // and ignores the barrier) unless both are explicitly ordered, or of
        // one independent group, and no barrier was recorded between them.
        // Immediate-context work, internal kernels, ordered workgroups and
        // indirect arguments keep that order, including aliasing, atomics and
        // compute-written indirect arguments.
        const bool independent = compute.independent_group != 0 &&
                                 compute.independent_group == previous->independent_group;
        if (barrier_pending ||
            !(independent || (compute.explicit_order && previous->explicit_order))) {
            m_recorder->memory_barrier_compute();
            m_dispatch_barriers.fetch_add(1, std::memory_order_relaxed);
        }
        const ComputeSlots left = compute_slots(*previous);
        for_each_slot(left.buffers & ~slots.buffers, [&](u32 i) { m_recorder->set_compute_buffer(nullptr, 0, i); });
        for_each_slot(left.textures & ~slots.textures, [&](u32 i) { m_recorder->set_compute_texture(nullptr, i); });
        for_each_slot(left.samplers & ~slots.samplers, [&](u32 i) { m_recorder->set_compute_sampler(nullptr, i); });
    }
    // Closing a preceding render pass can itself consume the last budget
    // unit, so apply the cap HERE, after close_open_pass, before this dispatch.
    keep = keep && m_encoders_since_commit < kMaxEncodersPerCommit - 1;
    const MarkedWrites marked(*this, compute.access);
    m_recorder->set_compute_pipeline(pipeline);
    // At an index two sources fill, the tables win over inline bytes, and
    // those over a direct buffer.
    for_each_slot(slots.direct, [&](u32 i) { m_recorder->set_compute_buffer(compute.buffers[i], compute.buffer_off[i], i); });
    for_each_slot(slots.textures, [&](u32 i) { m_recorder->set_compute_texture(compute.textures[i], i); });
    for_each_slot(slots.samplers, [&](u32 i) { m_recorder->set_compute_sampler(compute.samplers[i], i); });
    if (!compute.constants.empty() && !compute.ordered_workgroup_base_offset) {
        m_recorder->set_compute_bytes(compute.constants.data(),
                                      compute.constants.size(),
                                      BACKEND_INLINE_CONSTANT_BUFFER_INDEX);
    }
    for_each_slot(slots.tables, [&](u32 set) {
        m_recorder->set_compute_buffer(
            compute.descriptor_tables[set], compute.descriptor_offsets[set],
            BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + set);
    });
    m_recorder->use_compute_resources(compute.resident, compute.resident_read_count);
    for (const MetalResidentToken& token : compute.resident_logs) {
        m_recorder->use_compute_resident_log(token);
    }
    if (compute.ordered_workgroup_base_offset != 0) {
        const long sample = m_recorder->begin_compute_profile(
            pipeline, gpu_profile::ComputeDispatch::Ordered,
            static_cast<u64>(compute.gx) * compute.gy * compute.gz);
        auto constants = compute.constants;
        auto* base = constants.data() + compute.ordered_workgroup_base_offset;
        for (u32 z = 0; z < compute.gz; ++z) {
            for (u32 y = 0; y < compute.gy; ++y) {
                for (u32 x = 0; x < compute.gx; ++x) {
                    const u32 group[] = {x, y, z};
                    std::memcpy(base, group, sizeof(group));
                    m_recorder->set_compute_bytes(
                        constants.data(), constants.size(),
                        BACKEND_INLINE_CONSTANT_BUFFER_INDEX);
                    m_recorder->dispatch(1, 1, 1, compute.tx, compute.ty,
                                         compute.tz);
                    if (x + 1 < compute.gx || y + 1 < compute.gy ||
                        z + 1 < compute.gz) {
                        m_recorder->memory_barrier_compute();
                    }
                }
            }
        }
        m_recorder->end_compute_profile(sample);
    } else {
        const bool indirect = compute.indirect_args != nullptr;
        long sample = -1;
        if (switches::graphics_metal::gpu_profile_dispatch.enabled()) [[unlikely]] {
            const auto kind = indirect ? gpu_profile::ComputeDispatch::Indirect
                                       : gpu_profile::ComputeDispatch::Direct;
            sample = m_recorder->begin_compute_profile(pipeline, kind, 1);
        }
        if (indirect) {
            m_recorder->dispatch_indirect(compute.indirect_args,
                                          compute.indirect_offset, compute.tx,
                                          compute.ty, compute.tz);
        } else {
            m_recorder->dispatch(compute.gx, compute.gy, compute.gz, compute.tx,
                                 compute.ty, compute.tz);
        }
        if (sample >= 0) m_recorder->end_compute_profile(sample);
    }
    note_compute_batch(previous != nullptr);
    if (!keep) m_recorder->end_compute();
    // Preserve the existing 256 LOGICAL-dispatch/encoder commit budget even
    // though adjacent dispatches can now share a physical encoder.
    note_encoder_closed();
    // VITREO_GPU_WATCH_SPLIT=1: one command buffer per dispatch, so a slow or
    // stuck command buffer reported by gpu_watch names exactly one shader.
    // Diagnostic only -- it costs a commit per dispatch.
    const bool split = switches::graphics_metal::gpu_watch_split.enabled();
    if (split) flush_encoders();
    return keep;
}

void MetalSubmitQueue::flush_encoders() {
    if (m_lane) {
        // One command buffer per lane block (note_encoder_closed).
        m_encoders_since_commit = 0;
        return;
    }
    if (m_recorder && m_recorder->has_command_buffer()) {
        m_recorder->commit();
        m_list_committed = true;
    }
    m_encoders_since_commit = 0;
}

void MetalSubmitQueue::note_encoder_closed() {
    ++m_encoders_since_commit;
    // A lane's one command buffer holds the block's place on the queue: a
    // second one committed now would run after work enqueued since.
    if (m_lane) return;
    // Parks open thousands of encoders per frame. A single command buffer
    // that large plus waitUntilCompleted crashed the guest on scene load.
    if (m_encoders_since_commit >= kMaxEncodersPerCommit) {
        flush_encoders();
    }
}

namespace {

constexpr u32 kNoOpenPass = ~0u;
constexpr usize kMaxPendingStores = 32;

struct PendingStore {
    u32 begin{0};
    void* tex{nullptr};
    void* root{nullptr};
    u32 level{0};
    u32 slice{0};
    u32 plane{0};
    /// Slices of an array, or depth planes of a volume, from the first on
    /// (renderTargetArrayLength).
    u32 layers{1};
    /// Those a discard marker has named since, one bit each.
    u64 discarded{0};
    u32 color_bit{0};
    bool depth{false};
    bool stencil{false};
};

/// One bit for each of @p layers layers. 0: too many to track one by one.
constexpr u64 layer_bits(u32 layers) {
    return layers == 0 || layers > 64 ? 0 : ~u64{0} >> (64 - layers);
}

struct BoundTextures {
    std::array<void*, 16> tex{};
    std::array<void*, 16> vtex{};
    std::array<void*, 8> uav_buffer{};
    std::vector<void*> resident;
    void* stats{nullptr};
    void* vs_uav_table{nullptr};
    void* ps_uav_table{nullptr};
    bool counter_write{false};
    bool valid{false};
    u32 uav_texture_base{graphics::BACKEND_UAV_TEXTURE_BASE};

    /// draw_writes for the texture and buffer fields this walker tracks. A
    /// counter stays "writing" until the next keyframe: a later delta that
    /// unbinds one counter may leave another, and keeping the store is the
    /// safe side of that.
    [[nodiscard]] bool memory_write() const {
        if (counter_write || stats != nullptr || vs_uav_table != nullptr ||
            ps_uav_table != nullptr) {
            return true;
        }
        for (void* buffer : uav_buffer) {
            if (buffer != nullptr) return true;
        }
        for (u32 i = uav_texture_base; i < tex.size(); ++i) {
            if (tex[i] != nullptr) return true;
        }
        return false;
    }

    void clear_writes() {
        uav_buffer.fill(nullptr);
        stats = nullptr;
        vs_uav_table = nullptr;
        ps_uav_table = nullptr;
        counter_write = false;
    }
};

void* texture_resource_root(void* handle) {
    if (handle == nullptr) return nullptr;
    __unsafe_unretained id obj = (__bridge id)handle;
    // -conformsToProtocol: takes the runtime's protocol lock, which the
    // encode lanes then contend on for every bound handle. The answer
    // depends on the object's class alone, and a process has a handful of
    // Metal resource classes: remember each per thread.
    struct Known {
        Class cls;
        bool texture;
    };
    constexpr unsigned kKnown = 16;
    static thread_local Known known[kKnown];
    static thread_local unsigned known_count = 0;
    const Class cls = object_getClass(obj);
    bool texture = false;
    bool found = false;
    for (unsigned i = 0; i < known_count; ++i) {
        if (known[i].cls == cls) {
            texture = known[i].texture;
            found = true;
            break;
        }
    }
    if (!found) {
        texture = [obj conformsToProtocol:@protocol(MTLTexture)];
        if (known_count < kKnown) known[known_count++] = Known{cls, texture};
    }
    if (!texture) return nullptr;
    return texture_root(handle);
}

}  // namespace

HandleRootMemo::~HandleRootMemo() {
    flush();
    delete[] m_slots;
}

void* HandleRootMemo::root_of(void* handle) {
    if (handle == nullptr) return nullptr;
    if (m_slots == nullptr) m_slots = new Slot[kSlots];
    const auto bits = static_cast<u64>(reinterpret_cast<uintptr_t>(handle));
    static_assert(std::has_single_bit(kSlots));
    constexpr int kShift = 64 - std::countr_zero(kSlots);
    const usize home = static_cast<usize>((bits >> 4) * 0x9E3779B97F4A7C15ull >> kShift);
    usize empty = kSlots;
    for (usize i = 0; i < kProbe; ++i) {
        Slot& slot = m_slots[(home + i) & (kSlots - 1)];
        if (slot.key == handle) return slot.root;
        if (slot.key == nullptr) {
            empty = (home + i) & (kSlots - 1);
            break;
        }
    }
    if (empty != kSlots && m_used.size() >= kSlots / 4 * 3) {
        flush();
        empty = home;
    }
    void* const root = texture_resource_root(handle);
    if (empty == kSlots) {
        // A full run: the home slot takes the new handle. Lookups stop only
        // at an empty slot, so the other entries stay reachable.
        Slot& slot = m_slots[home];
        release_draw_handle(slot.key);
        retain_draw_handle(handle);
        slot = Slot{handle, root};
        return root;
    }
    retain_draw_handle(handle);
    m_slots[empty] = Slot{handle, root};
    m_used.push_back(static_cast<u32>(empty));
    return root;
}

void HandleRootMemo::flush() {
    for (const u32 at : m_used) {
        release_draw_handle(m_slots[at].key);
        m_slots[at] = Slot{};
    }
    m_used.clear();
}

HandleRootMemo& encode_root_memo() {
    static thread_local HandleRootMemo memo;
    return memo;
}

namespace {

/// Texture handles a DrawRun names. False when the bytes are not a delta
/// this walker understands: the caller then keeps every store still pending.
bool consume_draw_textures(const u8* record, u32 bytes, BoundTextures& bound) {
    if (bytes < sizeof(DeltaHead) + sizeof(DeltaParams)) return false;
    DeltaHead head{};
    std::memcpy(&head, record, sizeof(head));
    if (head.bytes < sizeof(DeltaHead) + sizeof(DeltaParams) ||
        head.bytes > bytes) {
        return false;
    }
    if ((head.flags & kDeltaKeyframe) != 0) {
        bound.tex.fill(nullptr);
        bound.vtex.fill(nullptr);
        bound.uav_texture_base = graphics::BACKEND_UAV_TEXTURE_BASE;
        bound.resident.clear();
        bound.clear_writes();
        bound.valid = true;
    } else if (!bound.valid) {
        return false;
    }
    const u8* p = record + sizeof(DeltaHead) + sizeof(DeltaParams);
    const u8* const end = record + head.bytes;
    for (u16 n = 0; n < head.entries; ++n) {
        if (p + sizeof(DeltaEntry) > end) return false;
        DeltaEntry entry{};
        std::memcpy(&entry, p, sizeof(entry));
        p += sizeof(entry);
        if (p + entry.bytes > end) return false;
        const u8* payload = p;
        p += entry.bytes;
        if (entry.field >= kFTex && entry.field < kFTex + 16 &&
            entry.bytes >= sizeof(void*)) {
            void* handle = nullptr;
            std::memcpy(&handle, payload, sizeof(handle));
            bound.tex[entry.field - kFTex] = handle;
        } else if (entry.field >= kFVTex && entry.field < kFVTex + 16 &&
                   entry.bytes >= sizeof(void*)) {
            void* handle = nullptr;
            std::memcpy(&handle, payload, sizeof(handle));
            bound.vtex[entry.field - kFVTex] = handle;
        } else if (entry.field == kFUavTextureBase) {
            bound.uav_texture_base = entry.a;
        } else if (entry.field == kFResident) {
            if (entry.a > 4096u ||
                static_cast<usize>(entry.a) * sizeof(void*) > entry.bytes) {
                return false;
            }
            bound.resident.resize(entry.a);
            if (entry.a != 0) {
                std::memcpy(bound.resident.data(), payload,
                            static_cast<usize>(entry.a) * sizeof(void*));
            }
        } else if (entry.field >= kFUav && entry.field < kFUav + 8 &&
                   entry.bytes >= sizeof(void*)) {
            void* handle = nullptr;
            std::memcpy(&handle, payload, sizeof(handle));
            bound.uav_buffer[entry.field - kFUav] = handle;
        } else if (entry.field >= kFCounter && entry.field < kFStats &&
                   entry.bytes >= sizeof(void*)) {
            void* handle = nullptr;
            std::memcpy(&handle, payload, sizeof(handle));
            if (handle != nullptr) bound.counter_write = true;
        } else if (entry.field == kFStats && entry.bytes >= sizeof(void*)) {
            void* handle = nullptr;
            std::memcpy(&handle, payload, sizeof(handle));
            bound.stats = handle;
        } else if (entry.field ==
                       kFVsTable + graphics::BACKEND_DESCRIPTOR_SET_UAV &&
                   entry.bytes >= sizeof(void*)) {
            void* handle = nullptr;
            std::memcpy(&handle, payload, sizeof(handle));
            bound.vs_uav_table = handle;
        } else if (entry.field ==
                       kFPsTable + graphics::BACKEND_DESCRIPTOR_SET_UAV &&
                   entry.bytes >= sizeof(void*)) {
            void* handle = nullptr;
            std::memcpy(&handle, payload, sizeof(handle));
            bound.ps_uav_table = handle;
        }
    }
    return true;
}

/// The pipeline bound after a DrawRun record, from @p pipeline before it.
/// False when the bytes are not a delta this walker understands.
bool delta_draw_pipeline(const u8* record, u32 bytes, void*& pipeline,
                         bool& keyframe) {
    if (bytes < sizeof(DeltaHead) + sizeof(DeltaParams)) return false;
    DeltaHead head{};
    std::memcpy(&head, record, sizeof(head));
    if (head.bytes < sizeof(DeltaHead) + sizeof(DeltaParams) ||
        head.bytes > bytes) {
        return false;
    }
    keyframe = (head.flags & kDeltaKeyframe) != 0;
    if (keyframe) pipeline = nullptr;
    const u8* p = record + sizeof(DeltaHead) + sizeof(DeltaParams);
    const u8* const end = record + head.bytes;
    for (u16 n = 0; n < head.entries; ++n) {
        if (p + sizeof(DeltaEntry) > end) return false;
        DeltaEntry entry{};
        std::memcpy(&entry, p, sizeof(entry));
        p += sizeof(entry);
        if (p + entry.bytes > end) return false;
        if (entry.field == kFPipeline && entry.bytes >= sizeof(void*)) {
            std::memcpy(&pipeline, p, sizeof(pipeline));
        }
        p += entry.bytes;
    }
    return true;
}

}  // namespace

void MetalSubmitQueue::plan_depth_free(OpList& ops) {
    m_clamp_ops_end = m_timestamp_ops_end = 0;
    OpList::difference_type timestamp = 0;  // past the last one, no work after it yet
    // A pass may leave its depth-stencil view off when no draw of it can
    // read or write depth or stencil: every draw's pipeline has a
    // depth-free twin (BackendPipelineDesc::depth_free_twin), the pass
    // clears neither plane, counts no occlusion and ends in this list (a
    // later list's draws of it are not seen here). An Encode closure or a
    // tile op while it is open may touch it, so it keeps the view. The
    // draw bind (encode_draw) re-checks each twin and reattaches depth if
    // one is missing, so a wrong answer here costs only time.
    struct PlannedPass {
        CsBeginPass* begin;
        u64 id;
        u32 group;
        bool ok;
        bool ended;
    };
    std::vector<PlannedPass> passes;
    std::vector<usize> open;
    const CsBeginPass* previous = nullptr;
    u32 group = 0;
    void* run_pipeline = nullptr;
    bool run_known = false;
    void* memo_pipeline = nullptr;
    bool memo_twin = false;
    const auto has_twin = [&](void* pipeline) {
        if (pipeline == nullptr) return false;
        if (pipeline != memo_pipeline) {
            memo_pipeline = pipeline;
            memo_twin = metal_depth_free_twin(pipeline) != nullptr;
        }
        return memo_twin;
    };
    const auto find_open = [&](u64 id) -> PlannedPass* {
        for (const usize i : open) {
            if (passes[i].id == id) return &passes[i];
        }
        return nullptr;
    };
    const auto fail_open = [&] {
        for (const usize i : open) passes[i].ok = false;
    };
    auto cursor = ops.begin();
    for (Op& op : ops) {
        ++cursor;
        // (A run's draws are looked at when it is decoded.)
        if (op.kind == OpKind::DrawRun || (op.kind == OpKind::Draw && op.draw && clamp_candidate(*op.draw))) {
            m_clamp_ops_end = cursor - ops.begin();
        }
        switch (op.kind) {
        case OpKind::Timestamp:
            timestamp = cursor - ops.begin();
            break;
        case OpKind::EndPass:
        case OpKind::DebugMarker:
        case OpKind::SignalFence:
        case OpKind::AttachmentBarrier:
        case OpKind::OrderingBarrier:
        case OpKind::StageBarrier:
            break;  // nothing the GPU spends time on (a WaitFence it may wait at)
        default:
            m_timestamp_ops_end = timestamp;
            break;
        }
        switch (op.kind) {
        case OpKind::BeginPass: {
            if (!op.begin) {
                fail_open();
                break;
            }
            CsBeginPass& begin = *op.begin;
            begin.depth_free = false;
            // A discard marker is never encoded: no encoder, no group.
            if (begin.discard_only) break;
            // descriptors_continue: these passes may share one encoder, so
            // they take one answer (see the group pass below).
            if (previous == nullptr || !descriptors_continue(*previous, begin)) {
                ++group;
            }
            previous = &begin;
            bool any_color = false;
            for (u32 i = 0; i < begin.color_count && i < begin.colors.size(); ++i) {
                any_color = any_color || begin.colors[i] != nullptr;
            }
            const bool ok = begin.depth != nullptr && any_color &&
                            !begin.clear_depth && !begin.clear_stencil &&
                            begin.visibility_buffer == nullptr;
            // A pass begun again under its id (a record-time split): the
            // newer descriptor is the one its later draws continue.
            for (usize k = 0; k < open.size(); ++k) {
                if (passes[open[k]].id != op.pass_id) continue;
                passes[open[k]].ok = false;
                open.erase(open.begin() + static_cast<std::ptrdiff_t>(k));
                break;
            }
            passes.push_back(PlannedPass{&begin, op.pass_id, group, ok, false});
            open.push_back(passes.size() - 1);
            break;
        }
        case OpKind::EndPass:
            for (usize k = 0; k < open.size(); ++k) {
                if (passes[open[k]].id != op.pass_id) continue;
                passes[open[k]].ended = true;
                open.erase(open.begin() + static_cast<std::ptrdiff_t>(k));
                break;
            }
            break;
        case OpKind::Draw:
            if (PlannedPass* pass = find_open(op.pass_id)) {
                if (!op.draw || !has_twin(op.draw->pipeline)) pass->ok = false;
            }
            break;
        case OpKind::DrawRun: {
            PlannedPass* pass = find_open(op.pass_id);
            const u8* record = op.run;
            const u8* const end = op.run + op.run_bytes;
            for (u32 i = 0; i < op.run_draws && record < end; ++i) {
                bool keyframe = false;
                DeltaHead head{};
                if (record + sizeof(DeltaHead) <= end) {
                    std::memcpy(&head, record, sizeof(head));
                }
                if (head.bytes == 0 ||
                    !delta_draw_pipeline(record, static_cast<u32>(end - record),
                                         run_pipeline, keyframe)) {
                    run_known = false;
                    if (pass) pass->ok = false;
                    break;
                }
                if (keyframe) run_known = true;
                if (pass && (!run_known || !has_twin(run_pipeline))) {
                    pass->ok = false;
                }
                record += head.bytes;
            }
            break;
        }
        case OpKind::Encode:
        case OpKind::TileMapping:
        case OpKind::TiledBarrier:
            fail_open();
            break;
        default:
            // Compute, blits and barriers end the encoder; the pass reopens
            // with the same descriptor and the same answer.
            break;
        }
    }
    std::vector<char> group_ok(static_cast<usize>(group) + 1, 1);
    for (const PlannedPass& pass : passes) {
        if (!pass.ok || !pass.ended) group_ok[pass.group] = 0;
    }
    u64 planned = 0;
    u64 depth_passes = 0;
    for (const PlannedPass& pass : passes) {
        if (pass.begin->depth == nullptr) continue;
        ++depth_passes;
        if (group_ok[pass.group] != 0) {
            pass.begin->depth_free = true;
            ++planned;
        }
    }
    m_depth_free_planned.fetch_add(planned, std::memory_order_relaxed);
    m_depth_passes_planned.fetch_add(depth_passes, std::memory_order_relaxed);
}

void MetalSubmitQueue::plan_store_elision(
    OpList& ops, std::vector<u32>& color_masks,
    std::vector<char>& depth_flags) {
    color_masks.clear();
    depth_flags.clear();
    std::vector<PendingStore> pending;
    pending.reserve(8);
    BoundTextures bound{};
    // Texture-view ancestry is immutable, so each resource is classified once
    // per frame (HandleRootMemo), including resources that are not textures.
    // Dependency checks still run for every occurrence: a later pass can add
    // another store.
    HandleRootMemo& roots = encode_root_memo();
    u32 open = kNoOpenPass;
    bool blind = false;
    // Discard markers (CsBeginPass::discard_only) not yet consumed: the
    // view's contents are undefined until the next pass attaching it loads
    // DontCare. Anything else naming the texture first -- a read, a copy, a
    // draw or dispatch that may write it -- or an op this walk cannot see
    // into, cancels it: keeping contents is always a valid "undefined".
    struct PendingDiscard {
        void* tex{nullptr};
        void* root{nullptr};
        u32 level{0};
        u32 slice{0};
        bool depth{false};
        bool depth_plane{false};
        bool stencil_plane{false};
    };
    std::vector<PendingDiscard> discards;
    // Pass ids of the markers, whose EndPass ends nothing.
    std::vector<u64> marker_ids;
    // The pass begun and not yet ended, whose later draws may write any of
    // its attachments.
    const CsBeginPass* open_begin = nullptr;

    const auto keep_all = [&] {
        pending.clear();
        blind = true;
        discards.clear();
    };
    const auto drop_or_keep = [&](PendingStore& view, bool drop) {
        if (drop) {
            if (view.depth) {
                depth_flags[view.begin] = 1;
            } else {
                color_masks[view.begin] |= view.color_bit;
            }
        }
    };
    const auto forget_root = [&](void* root) {
        if (root == nullptr) return;
        for (usize i = 0; i < pending.size();) {
            // A sample needs the stored texels, including a sample of the
            // pass that is still open: that draw restarts the encoder and
            // reloads the attachment.
            if (pending[i].tex == root || pending[i].root == root) {
                pending[i] = pending.back();
                pending.pop_back();
                continue;
            }
            ++i;
        }
    };
    // A UAV or statistics write restarts the encoder and reloads every
    // attachment of the pass that is open, whether or not the write names
    // them.
    const auto keep_open_pass = [&] {
        if (open == kNoOpenPass) return;
        for (usize i = 0; i < pending.size();) {
            if (pending[i].begin == open) {
                pending[i] = pending.back();
                pending.pop_back();
                continue;
            }
            ++i;
        }
    };
    const auto note_handle = [&](void* handle) {
        if ((pending.empty() && discards.empty()) || handle == nullptr) return;
        void* const root = roots.root_of(handle);
        forget_root(root);
        if (root == nullptr) return;
        for (usize i = 0; i < discards.size();) {
            if (discards[i].tex == root || discards[i].root == root) {
                discards[i] = discards.back();
                discards.pop_back();
                continue;
            }
            ++i;
        }
    };
    const auto note_bound = [&] {
        if (pending.empty() && discards.empty()) return;
        for (void* handle : bound.tex) note_handle(handle);
        for (void* handle : bound.vtex) note_handle(handle);
        for (void* handle : bound.resident) note_handle(handle);
    };
    // Whether layers of @p view are among the @p layers attached from
    // (@p slice, @p plane) on: an array's are its slices, a volume's its
    // depth planes, and the other index is 0.
    const auto overlaps = [&roots](const PendingStore& view, void* tex, u32 level,
                                   u32 slice, u32 plane, u32 layers) {
        if (tex == nullptr || level != view.level) return false;
        const u64 first = u64{slice} + plane, view_first = u64{view.slice} + view.plane;
        if (first >= view_first + view.layers || view_first >= first + layers) return false;
        if (tex == view.tex) return true;
        void* const root = roots.root_of(tex);
        return root == view.root || root == view.tex;
    };
    // ... and every layer of it is.
    const auto covers = [](const PendingStore& view, u32 slice, u32 plane, u32 layers) {
        const u64 first = u64{slice} + plane, view_first = u64{view.slice} + view.plane;
        return first <= view_first && view_first + view.layers <= first + layers;
    };
    const auto consume_begin = [&](const CsBeginPass& next) {
        if (blind) return;
        const u32 layers = std::max(1u, next.render_target_array_length);
        for (usize i = 0; i < pending.size();) {
            PendingStore& view = pending[i];
            if (view.begin == open) {
                ++i;
                continue;
            }
            bool attached = false;
            // The pass clears every layer the store wrote, and loads none.
            bool cleared = false;
            bool loaded = false;
            if (!view.depth) {
                for (u32 j = 0; j < next.color_count && j < next.colors.size();
                     ++j) {
                    if (!overlaps(view, next.colors[j], next.color_levels[j],
                                  next.color_slices[j],
                                  next.color_depth_planes[j], layers)) {
                        continue;
                    }
                    attached = true;
                    if (next.clear_color || ((next.color_clear_mask >> j) & 1u) != 0) {
                        cleared |= covers(view, next.color_slices[j],
                                          next.color_depth_planes[j], layers);
                    } else {
                        loaded = true;
                    }
                }
            } else if (next.depth != nullptr && !next.depth_free &&
                       overlaps(view, next.depth, next.depth_level,
                                next.depth_slice, 0, layers)) {
                attached = true;
                cleared = next.clear_depth &&
                          (!view.stencil || next.clear_stencil) &&
                          covers(view, next.depth_slice, 0, layers);
            }
            if (!attached) {
                ++i;
                continue;
            }
            if (view.begin == open) {
                ++i;
                continue;
            }
            drop_or_keep(view, cleared && !loaded);
            pending[i] = pending.back();
            pending.pop_back();
        }
    };
    const auto add_view = [&](u32 begin, void* tex, u32 level, u32 slice,
                              u32 plane, u32 layers, u32 color_bit, bool depth,
                              bool stencil) {
        if (blind || tex == nullptr || pending.size() >= kMaxPendingStores) {
            return;
        }
        PendingStore view{};
        view.begin = begin;
        view.tex = tex;
        view.root = roots.root_of(tex);
        view.level = level;
        view.slice = slice;
        view.plane = plane;
        view.layers = std::max(1u, layers);
        view.color_bit = color_bit;
        view.depth = depth;
        view.stencil = stencil;
        pending.push_back(view);
    };

    for (Op& op : ops) {
        switch (op.kind) {
        case OpKind::BeginPass: {
            const u32 index = static_cast<u32>(color_masks.size());
            color_masks.push_back(0);
            depth_flags.push_back(0);
            if (!op.begin) {
                open = index;
                keep_all();
                break;
            }
            CsBeginPass& next = *op.begin;
            next.color_load_discard_mask = 0;
            if (!next.discard_only) {
                next.depth_load_discard = false;
                next.stencil_load_discard = false;
            }
            if (next.discard_only) {
                marker_ids.push_back(op.pass_id);
                PendingDiscard d{};
                d.depth = next.color_count == 0;
                d.tex = d.depth ? next.depth : next.colors[0];
                if (d.tex == nullptr) break;
                d.root = roots.root_of(d.tex);
                d.level = d.depth ? next.depth_level : next.color_levels[0];
                d.slice = d.depth ? next.depth_slice : next.color_slices[0];
                d.depth_plane = !d.depth || next.depth_load_discard;
                d.stencil_plane = d.depth && next.stencil_load_discard;
                // Attached to a pass that has not ended: its later draws
                // define the contents again.
                if (open_begin != nullptr) {
                    const auto names = [&](void* attachment) {
                        if (attachment == nullptr) return false;
                        void* const root = roots.root_of(attachment);
                        return attachment == d.tex || root == d.root || root == d.tex;
                    };
                    bool attached = names(open_begin->depth) || names(open_begin->resolve);
                    for (u32 j = 0; !attached && j < open_begin->color_count &&
                                    j < open_begin->colors.size();
                         ++j) {
                        attached = names(open_begin->colors[j]);
                    }
                    if (attached) break;
                }
                // The store of an ended pass that left this view is dropped
                // when markers cover every layer and plane that pass stored
                // (none is pending once the walk is blind to stores).
                for (usize i = 0; i < pending.size();) {
                    PendingStore& view = pending[i];
                    if (view.begin != open && view.depth == d.depth &&
                        overlaps(view, d.tex, d.level, d.slice, 0, 1) &&
                        (!d.depth || (d.depth_plane &&
                                      (!view.stencil || d.stencil_plane))) &&
                        layer_bits(view.layers) != 0 &&
                        (view.discarded |= u64{1} << (d.slice - view.slice - view.plane)) ==
                            layer_bits(view.layers)) {
                        drop_or_keep(view, true);
                        pending[i] = pending.back();
                        pending.pop_back();
                        continue;
                    }
                    ++i;
                }
                discards.push_back(d);
                break;
            }
            open = index;
            open_begin = &next;
            // A pass whose every attached layer a marker reaches loads that
            // view DontCare, unless it clears it; one that attaches others
            // too loads them all. The markers are used up either way.
            const u32 layers = std::max(1u, next.render_target_array_length);
            const auto attaches = [&](const PendingDiscard& d, void* tex, u32 level, u32 slice) {
                if (tex == nullptr || level != d.level || d.slice < slice ||
                    d.slice - slice >= layers) return false;
                void* const root = roots.root_of(tex);
                return tex == d.tex || root == d.root || root == d.tex;
            };
            std::array<u64, 8> color_layers{};
            static_assert(std::tuple_size_v<decltype(next.colors)> <= 8);
            u64 depth_layers = 0, stencil_layers = 0;
            for (usize k = 0; k < discards.size();) {
                const PendingDiscard& d = discards[k];
                bool used = false;
                const auto bit = [&](u32 slice) {
                    return d.slice - slice < 64 ? u64{1} << (d.slice - slice) : 0;
                };
                if (!d.depth) {
                    for (u32 j = 0; j < next.color_count && j < next.colors.size(); ++j) {
                        if (next.color_depth_planes[j] != 0 ||
                            !attaches(d, next.colors[j], next.color_levels[j],
                                      next.color_slices[j])) continue;
                        used = true;
                        color_layers[j] |= bit(next.color_slices[j]);
                    }
                } else if (!next.depth_free &&
                           attaches(d, next.depth, next.depth_level, next.depth_slice)) {
                    used = true;
                    if (d.depth_plane) depth_layers |= bit(next.depth_slice);
                    if (d.stencil_plane) stencil_layers |= bit(next.depth_slice);
                }
                if (used) {
                    discards[k] = discards.back();
                    discards.pop_back();
                    continue;
                }
                ++k;
            }
            if (const u64 all = layer_bits(layers); all != 0) {
                for (u32 j = 0; j < next.color_count && j < next.colors.size(); ++j) {
                    if (color_layers[j] == all && !next.clear_color &&
                        ((next.color_clear_mask >> j) & 1u) == 0) {
                        next.color_load_discard_mask |= static_cast<u8>(1u << j);
                    }
                }
                if (depth_layers == all && !next.clear_depth) next.depth_load_discard = true;
                if (stencil_layers == all && next.stencil && !next.clear_stencil) {
                    next.stencil_load_discard = true;
                }
            }
            consume_begin(next);
            if (op.begin->resolve != nullptr) break;
            const CsBeginPass& pass = *op.begin;
            for (u32 i = 0; i < pass.color_count && i < pass.colors.size();
                 ++i) {
                add_view(index, pass.colors[i], pass.color_levels[i],
                         pass.color_slices[i], pass.color_depth_planes[i],
                         layers, 1u << i, false, false);
            }
            if (!pass.depth_free) {
                add_view(index, pass.depth, pass.depth_level, pass.depth_slice,
                         0, layers, 0, true, pass.stencil);
            }
            break;
        }
        case OpKind::EndPass:
            if (std::find(marker_ids.begin(), marker_ids.end(), op.pass_id) !=
                marker_ids.end()) {
                break;
            }
            open = kNoOpenPass;
            open_begin = nullptr;
            break;
        case OpKind::Draw:
            if (!op.draw) {
                discards.clear();
                break;
            }
            if (blind && discards.empty()) break;
            if (!pending.empty() || !discards.empty()) {
                if (!op.draw->resources_in_tables) {
                    for (void* handle : op.draw->textures) note_handle(handle);
                    for (void* handle : op.draw->vertex_textures) note_handle(handle);
                }
                for (void* handle : op.draw->residency()) note_handle(handle);
            }
            // A heap window may read any texture its heap names: keep
            // every pending store.
            if (!op.draw->resident_logs.empty()) keep_all();
            if (draw_writes(*op.draw)) keep_open_pass();
            break;
        case OpKind::DrawRun: {
            const u8* record = op.run;
            const u8* const end = op.run + op.run_bytes;
            for (u32 i = 0; i < op.run_draws && record < end; ++i) {
                if (record + sizeof(DeltaHead) > end) {
                    keep_all();
                    break;
                }
                DeltaHead head{};
                std::memcpy(&head, record, sizeof(head));
                if (head.bytes == 0 || record + head.bytes > end ||
                    !consume_draw_textures(record, head.bytes, bound)) {
                    keep_all();
                    break;
                }
                note_bound();
                if (bound.memory_write()) keep_open_pass();
                record += head.bytes;
            }
            break;
        }
        case OpKind::Compute:
            if (!op.compute) {
                discards.clear();
                break;
            }
            if (blind && discards.empty()) break;
            for (void* handle : op.compute->textures) note_handle(handle);
            for (void* handle : op.compute->resident) note_handle(handle);
            if (!op.compute->resident_logs.empty()) keep_all();
            break;
        case OpKind::Resolve:
        case OpKind::BlitRegion:
        case OpKind::UploadTexture:
        case OpKind::DownloadTexture:
        case OpKind::GenerateMips:
            note_handle(op.blit_src);
            note_handle(op.blit_dst);
            break;
        case OpKind::Present:
            note_handle(op.present_src);
            break;
        case OpKind::CopyBuffer:
        case OpKind::FillBuffer:
        case OpKind::DebugMarker:
        case OpKind::Timestamp:
        case OpKind::SignalFence:
        case OpKind::WaitFence:
        case OpKind::OrderingBarrier:
        case OpKind::StageBarrier:
            break;
        case OpKind::AttachmentBarrier:
            // Pending stores: as before, every one is kept from here on.
            pending.clear();
            blind = true;
            // A discarded texture leaving its attachment state may be
            // written next by a shader this walk cannot see (a descriptor
            // heap window names no resource per draw): its marker ends here,
            // since the next pass attaching it must load that write. D3D12
            // allows no such write without this transition. An unscoped
            // boundary may stand for any texture. A scoped aliasing barrier
            // (fence_value 0) makes no texture writable that was not, so
            // the usual "aliasing barrier, discard, clear" keeps its marker.
            if (op.blit_src == nullptr) {
                discards.clear();
            } else if (op.fence_value == 1) {
                note_handle(op.blit_src);
            }
            break;
        default:
            // Tile maps and anything else can read an attachment through a
            // field this walk does not name.
            keep_all();
            break;
        }
    }
}

namespace {
class ImmediateCompletion final : public GpuCompletion {
public:
    bool wait() override {
        std::unique_lock lock(m_mutex);
        m_cv.wait(lock, [&] { return ready(); });
        return m_success;
    }
    bool ready() const override {
        return m_done.load(std::memory_order_acquire);
    }
    void complete(bool success) {
        std::lock_guard lock(m_mutex);
        m_success = success;
        m_done.store(true, std::memory_order_release);
        m_cv.notify_all();
    }
private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::atomic<bool> m_done{false};
    bool m_success{false};
};
} // namespace

class MetalSubmitQueue::ImmediateLease final : public BackendImmediateExecution {
public:
    explicit ImmediateLease(MetalSubmitQueue& queue) : m_queue(queue) {}
    ~ImmediateLease() override {
        m_queue.end_immediate();
        m_queue.m_native_mutex.unlock();
    }
private:
    MetalSubmitQueue& m_queue;
};

bool MetalSubmitQueue::immediate_on_this_thread() const noexcept {
    return t_immediate == this;
}

bool MetalSubmitQueue::start_immediate() {
    // Submit the older shared recording first. Never wait for native ownership
    // with m_mu held: the worker's completion and dequeue paths require m_mu.
    for (;;) {
        (void)submit();
        if (pthread_main_np() != 0) {
            // The presentation worker can hold native ownership while waiting
            // for a drawable whose acquisition needs the main run loop. Pump
            // before taking either mutex and before installing this lease.
            while (!m_native_mutex.try_lock()) {
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true);
                if (!m_running.load(std::memory_order_acquire)) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        } else {
            m_native_mutex.lock();
        }
        {
            std::unique_lock lock(m_mu);
            if (!m_running.load(std::memory_order_acquire)) {
                m_native_mutex.unlock();
                return false;
            }
            if (m_pending.empty() && !m_encode_busy && m_recording.empty() &&
                m_prologue.empty() && m_submit_gen - m_gpu_gen < kMaxListsInFlight) {
                m_immediate_gen = ++m_submit_gen;
                m_submit_gen_published.store(m_submit_gen, std::memory_order_release);
                m_immediate_active = true;
                t_immediate = this;
                t_recorded_generation = m_immediate_gen;
                break_delta_chain_locked();
                break;
            }
        }
        m_native_mutex.unlock();
        std::unique_lock lock(m_mu);
        m_cv.wait_for(lock, std::chrono::milliseconds(1));
    }
    if (!m_recorder) {
        m_recorder = std::make_unique<MetalCommandRecorder>(
            native_queue());
    }
    m_delta_valid = false;
    m_list_committed = false;
    return true;
}

std::unique_ptr<BackendImmediateExecution> MetalSubmitQueue::begin_immediate() {
    // A nested or captured scope cannot acquire the same native encoder twice.
    if (t_immediate != nullptr || t_capture != nullptr) return nullptr;
    // A lease records nothing, so its work could not wait for the independent
    // stream's, nor that for its own (order_recording_locked).
    if (independent_queue() != nullptr) return nullptr;
    if (!start_immediate()) return nullptr;
    return std::make_unique<ImmediateLease>(*this);
}

void MetalSubmitQueue::encode_immediate(Op&& op) {
    @autoreleasepool {
        clamp_cache_clear();
        const CsCompute* previous = m_immediate_compute && m_immediate_compute->compute
            ? &*m_immediate_compute->compute : nullptr;
        if (previous && op.kind != OpKind::Compute) {
            m_recorder->end_compute();
            previous = nullptr;
            release_op(*m_immediate_compute);
            m_immediate_compute.reset();
        }
        const Op* present = nullptr;
        u64 begins = 0, ends = 0;
        encode_op(op, m_immediate_gen, previous, present,
                  compute_batch_enabled(), 0, false, begins, ends);
        t_recorded_generation = m_immediate_gen;
        if (begins) m_begin_passes_encoded.fetch_add(begins, std::memory_order_relaxed);
        if (ends) m_end_passes_encoded.fetch_add(ends, std::memory_order_relaxed);
        if (op.kind == OpKind::BeginPass) {
            // The direct draw borrows its push bytes only until return, but a
            // render-pass descriptor must survive until EndPass or reopening.
            carry_live_passes();
            if (m_immediate_begin) release_op(*m_immediate_begin);
            m_immediate_begin = std::move(op);
            if (m_open_pass != 0) m_open_begin = &*m_immediate_begin->begin;
        } else if (op.kind == OpKind::Compute && previous) {
            if (m_immediate_compute) release_op(*m_immediate_compute);
            m_immediate_compute = std::move(op);
        } else {
            if (op.kind == OpKind::Compute && m_immediate_compute) {
                release_op(*m_immediate_compute);
                m_immediate_compute.reset();
            }
            release_op(op);
        }
    }
}

std::shared_ptr<GpuCompletion> MetalSubmitQueue::flush_immediate(bool retire_generation) {
    @autoreleasepool {
        if (m_immediate_compute) {
            m_recorder->end_compute();
            release_op(*m_immediate_compute);
            m_immediate_compute.reset();
        }
        close_open_pass();
        carry_live_passes();
        if (m_immediate_begin) {
            release_op(*m_immediate_begin);
            m_immediate_begin.reset();
        }
        // This token names precisely this CB, not the lease's global generation.
        // Query resolve callbacks may depend on it before the lease has ended.
        auto completion = std::make_shared<ImmediateCompletion>();
        auto carries = std::move(m_list_carries);
        m_list_carries.clear();
        m_recorder->ensure_begun();
        id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)
            m_recorder->command_buffer_for_encoders();
        [cb addCompletedHandler:^(id<MTLCommandBuffer> finished) {
            complete_visibility_carries(carries);
            completion->complete(finished.status == MTLCommandBufferStatusCompleted);
        }];
        if (retire_generation) {
            m_recorder->commit_with_handler(
                [](u64 gen) { MetalSubmitQueue::instance().list_completed(gen); },
                m_immediate_gen);
        } else {
            m_recorder->commit();
        }
        m_encoders_since_commit = 0;
        m_list_committed = true;
        return completion;
    }
}

void MetalSubmitQueue::end_immediate() {
    if (!immediate_on_this_thread()) return;
    // This CB retires the whole lease, including earlier query/tiled commits.
    // Later generations cannot encode until native ownership is released.
    (void)flush_immediate(true);
    m_recorder->recycle_constant_slabs_after_present();
    m_list_committed = false;
    t_immediate = nullptr;
    {
        std::lock_guard lock(m_mu);
        m_immediate_active = false;
        m_cv.notify_all();
    }
}

bool MetalSubmitQueue::wait_immediate(u64 generation) {
    // Synchronous readback relinquishes native ownership before a GPU wait.
    // Finalize G first; a later producer can now encode G+1 without retiring a
    // still-open lease. Reacquiring reserves a new generation in stream order.
    if (generation == 0) generation = m_immediate_gen;
    end_immediate();
    m_native_mutex.unlock();
    const bool success = wait_for_generation(generation);
    const bool resumed = start_immediate();
    // Shutdown may prevent resuming. The RAII owner still owns the mutex so its
    // destructor can release it uniformly; it has no live immediate generation.
    if (!resumed) m_native_mutex.lock();
    return success && resumed;
}

[[gnu::always_inline]] inline void MetalSubmitQueue::encode_op_begin_pass(
    Op& op, bool profile, u32 discard_colors, bool discard_depth, u64& begins) {
    if (op.begin->discard_only) {
        m_skipped_discard_pass = op.pass_id;
        return;
    }
    ++begins;
    if (profile) frame_profile::add(frame_profile::Counter::PassesBegun);

    note_live_begin(op.pass_id, *op.begin);
    if (can_continue_pass(*op.begin)) {
        // Same attachments, loaded: carry on in the open encoder.
        if (!m_open_pass_merged) {
            const CsBeginPass& open = *m_open_begin;
            u32 n = 0;
            const auto add = [&](void* texture) {
                if (texture == nullptr) return;
                m_open_attachment_roots[n++] = texture;
                void* root = texture_root(texture);
                if (root != texture) {
                    m_open_attachment_roots[n++] = root;
                }
            };
            for (u32 i = 0;
                 i < open.color_count && i < open.colors.size();
                 ++i) {
                add(open.colors[i]);
            }
            add(open.depth);
            m_open_attachment_root_count = n;
            m_open_pass_merged = true;
        }
        m_open_pass = op.pass_id;
        m_open_pass_ended = false;
        m_open_begin = &*op.begin;
        m_recorder->add_vertex_access(pass_access(*op.begin, true));
        mark_pass_writes(*op.begin);
        m_passes_continued.fetch_add(1, std::memory_order_relaxed);
        if (profile) {
            frame_profile::add(frame_profile::Counter::PassesMerged);
        }
        if (op.begin->visibility_buffer != nullptr) {
            m_recorder->set_visibility_counting(
                op.begin->visibility_offset);
        }
        return;
    }
    if (m_open_pass != 0) {
        close_open_pass();
    }
    {
        if (discard_colors != 0 || discard_depth) {
            m_stores_elided.fetch_add(
                static_cast<u64>(std::popcount(discard_colors)) +
                    (discard_depth ? 1u : 0u),
                std::memory_order_relaxed);
        }
        encode_begin_pass(*op.begin, discard_colors, discard_depth);
    }
    m_open_pass =
        m_recorder && m_recorder->has_render_encoder() ? op.pass_id
                                                       : 0;
    m_open_begin = m_open_pass != 0 ? &*op.begin : nullptr;
    // A cleared or discarded attachment is not what memory holds.
    m_open_depth_dirty = op.begin->clear_depth ||
                         op.begin->depth_load_discard ||
                         op.begin->depth_undefined ||
                         !op.begin->preserve;
    m_open_stencil_dirty = op.begin->clear_stencil ||
                           op.begin->stencil_load_discard ||
                           op.begin->stencil_undefined ||
                           !op.begin->preserve;
    m_open_color_dirty = op.begin->clear_color ||
                         op.begin->color_clear_mask != 0 ||
                         op.begin->color_load_discard_mask != 0 ||
                         op.begin->color_undefined != 0 ||
                         !op.begin->preserve;
}

[[gnu::always_inline]] inline void MetalSubmitQueue::encode_op_draw_run(Op& op, bool profile) {
    if (profile) {
        frame_profile::add(frame_profile::Counter::EncodedDraws, op.run_draws);
    }
    const u8* record = op.run;
    const u8* const end = op.run + op.run_bytes;
    // An index-clamp miss inside the run resumes its preclamp from the
    // record being encoded (clamped_indexed_indirect_args).
    m_encode_run_active = true;
    m_encode_run_end = end;
    for (u32 i = 0; i < op.run_draws && record < end; ++i) {
        const auto* head = reinterpret_cast<const DeltaHead*>(record);
        m_encode_run_next = record + head->bytes;
        m_encode_run_left = op.run_draws - i - 1u;
        if (!apply_delta(record, m_delta_state, m_delta_valid)) {
            static std::atomic<bool> told{false};
            if (!told.exchange(true)) {
                std::fprintf(stderr,
                             "[r3] ERROR: a delta draw with no "
                             "keyframe before it was dropped\n");
            }
        } else {
            if (delta_record::verify() &&
                cs_draw_state_hash(m_delta_state) != head->hash) {
                std::fprintf(stderr,
                             "[r3] VERIFY FAILED: the applied "
                             "delta draw state differs from the "
                             "recorded draw (pass %llu)\n",
                             static_cast<unsigned long long>(
                                 op.pass_id));
                std::abort();
            }
            encode_draw_in_pass(m_delta_state, op.pass_id);
        }
        record += head->bytes;
    }
    m_encode_run_active = false;
}

void MetalSubmitQueue::encode_op_timestamp(Op& op) {
    // A timestamp is "the GPU has finished everything before
    // this", so it ends the command buffer here and takes that
    // buffer's GPUEndTime. Command buffers on one queue retire in
    // order, and an empty one still reports a GPUEndTime after
    // its predecessors (measured), so a timestamp with no work
    // since the last split is ordered correctly too.
    //
    // Once the device samples encoder ends (metal_timestamp_samples.hpp),
    // the timestamp instead takes the latest end of the work before it,
    // read when the command buffer completes: no pass break, no commit.
    if (m_recorder && op.timestamp && m_recorder->bind_timestamp(op.timestamp)) {
        return;
    }
    timestamp_samples::note_split();
    close_open_pass();
    if (m_recorder && op.timestamp) {
        m_recorder->ensure_begun();
        m_recorder->commit_with_end_time(
            [](void* context, double gpu_end_seconds) {
                auto* cell = static_cast<
                    std::shared_ptr<MetalTimestampCell>*>(context);
                (*cell)->gpu_ns.store(
                    static_cast<u64>(std::llround(
                        gpu_end_seconds * 1e9)),
                    std::memory_order_relaxed);
                (*cell)->done.store(true,
                                    std::memory_order_release);
                delete cell;
            },
            new std::shared_ptr<MetalTimestampCell>(op.timestamp));
        m_list_committed = true;
        m_encoders_since_commit = 0;
    }
}

[[gnu::always_inline]] inline void MetalSubmitQueue::encode_op_debug_marker(Op& op) {
    // Applied where it stands: inside an open pass it marks that
    // pass's encoder (MetalCommandRecorder mirrors open groups
    // onto every encoder and balances them), so a marker never
    // splits a pass.
    if (!m_recorder) return;
    switch (op.debug_marker) {
    case DebugMarker::Push:
        m_recorder->push_debug_group(op.debug_label);
        break;
    case DebugMarker::Pop:
        m_recorder->pop_debug_group();
        break;
    case DebugMarker::Signpost:
        m_recorder->insert_debug_signpost(op.debug_label);
        break;
    }
}

void MetalSubmitQueue::encode_op_tile_mapping(Op& op, u64 gpu_gen) {
    // The command buffer so far signals the shared event, the
    // Metal 4 queue waits for it and updates the mappings, and
    // the next command buffer waits for the update (Metal orders
    // events against command-buffer boundaries).
    close_open_pass();
    auto& tiled = MetalTiled::instance();
    if (m_recorder && op.tiles && tiled.available()) {
        const u64 before = tiled.take_event_values();
        m_recorder->ensure_begun();
        m_recorder->signal_event(tiled.event(), before);
        flush_encoders();
        tiled.encode(op.tiles, before, before + 1, gpu_gen);
        m_recorder->ensure_begun();
        m_recorder->wait_for_event(tiled.event(), before + 1);
    }
}

[[gnu::always_inline]] inline void MetalSubmitQueue::encode_op_attachment_barrier(Op& op) {
    // The open pass stores its attachments; a later pass with
    // the same ones loads them in a new encoder. A transition
    // of an unrelated standalone texture need not store tiles.
    if (m_open_pass == 0) {
        note_attachment_barrier(op.blit_src != nullptr, false, false);
        return;
    }
    const void* root = texture_root(op.blit_src);
    bool needed = op.blit_src == nullptr || root == nullptr;
    const char* reason = "op:AttachmentBarrier:unscoped";
    // A transition (attachment_transition, fence_value 1) ends the pass only
    // when the texture it names is attached: it changes that resource's
    // state and no other. An aliasing barrier keeps the overlap test.
    const bool transition = op.fence_value == 1;
    if (!needed && transition) {
        needed = m_open_begin == nullptr;
        reason = "op:AttachmentBarrier:attached";
        const auto is = [&](void* attachment) {
            return attachment_is_scope(attachment, root);
        };
        if (!needed)
            needed = is(m_open_begin->depth) || is(m_open_begin->resolve);
        for (u32 i = 0; !needed && i < m_open_begin->color_count &&
             i < m_open_begin->colors.size(); ++i)
            needed = is(m_open_begin->colors[i]);
    } else if (!needed && m_open_begin) {
        reason = "op:AttachmentBarrier:may-alias";
        const auto matches = [&](void* attachment) {
            return attachment_may_alias_scope(attachment, root);
        };
        needed = matches(m_open_begin->depth) || matches(m_open_begin->resolve);
        for (u32 i = 0; !needed && i < m_open_begin->color_count &&
             i < m_open_begin->colors.size(); ++i)
            needed = matches(m_open_begin->colors[i]);
    }
    note_attachment_barrier(op.blit_src != nullptr, needed, !needed);
    static const bool pass_break_diag =
        switches::graphics_shared::metal_pass_break_diag.enabled();
    if (pass_break_diag || frame_profile::enabled()) {
        note_pass_break_reason(needed ? reason
                               : transition ? "kept:AttachmentBarrier:transition"
                                            : "kept:AttachmentBarrier:alias",
                               needed);
    }
    if (needed) close_open_pass();
}

void MetalSubmitQueue::encode_op(Op& op, u64 gpu_gen,
    const CsCompute*& previous_compute, const Op*& present,
    bool keep_compute, u32 discard_colors, bool discard_depth,
    u64& begins, u64& ends) {
    const bool profile = frame_profile::enabled();
            // Anything but a pass boundary or a draw may write a buffer an
            // index-clamp shadow was built from; a draw stales the shadows of
            // the buffers it may write in encode_draw (clamp_note_draw_writes).
            if (op.kind != OpKind::BeginPass && op.kind != OpKind::EndPass &&
                op.kind != OpKind::Draw && op.kind != OpKind::DrawRun &&
                op.kind != OpKind::DebugMarker) {
                ++m_clamp_epoch;
                if (profile) [[unlikely]] m_clamp_epoch_reason = clamp_miss_label(op.kind);
            }
            std::optional<MarkedWrites> marked;
            if (op.access) marked.emplace(*this, op.access);
            switch (op.kind) {
            case OpKind::BeginPass:
                encode_op_begin_pass(op, profile, discard_colors, discard_depth, begins);
                break;
            case OpKind::Draw:
                // A full draw is state the DrawRuns after it do not know:
                // the next one starts from a keyframe (break_delta_chain).
                m_delta_valid = false;
                if (op.draw->indirect_stride != 0) {
                    encode_indirect_run(*op.draw, op.pass_id, op.resumed);
                } else {
                    for (u32 i = 0; i < op.draw->repetitions; ++i) {
                        encode_draw_in_pass(*op.draw, op.pass_id, op.resumed || i != 0);
                    }
                }
                if (profile) frame_profile::add(frame_profile::Counter::EncodedDraws,
                                               op.draw->repetitions);
                break;
            case OpKind::DrawRun:
                encode_op_draw_run(op, profile);
                break;
            case OpKind::EndPass:
                if (op.pass_id != 0 && op.pass_id == m_skipped_discard_pass) {
                    m_skipped_discard_pass = 0;
                    break;
                }
                ++ends;
                note_live_end(op.pass_id);
                if (op.pass_id != 0 && op.pass_id == m_open_pass) {
                    // VITREO_GPU_WATCH_SPLIT=1 also isolates each render
                    // pass, so a stuck buffer names one pass's draws.
                    const bool split = gpu_watch_split();
                    if (split || !pass_merge_enabled()) {
                        close_open_pass();
                        if (split) flush_encoders();
                    } else {
                        // Kept open for a following pass on the same
                        // attachments; any other op closes it.
                        m_open_pass_ended = true;
                    }
                }
                break;
            case OpKind::Resolve:
                close_open_pass();
                if (m_recorder && op.blit_src && op.blit_dst) {
                    m_recorder->resolve_msaa_texture(
                        op.blit_src, op.blit_dst, op.blit_src_level,
                        op.blit_src_slice, op.blit_dst_level,
                        op.blit_dst_slice);
                    note_encoder_closed();
                }
                break;
            case OpKind::BlitRegion:
                close_open_pass();
                if (m_recorder && op.blit_src && op.blit_dst) {
                    m_recorder->ensure_begun();
                    m_recorder->blit_copy_texture_region(
                        op.blit_src, op.blit_src_x, op.blit_src_y, op.blit_dst,
                        op.blit_dst_x, op.blit_dst_y, op.width, op.height,
                        op.blit_src_level, op.blit_src_slice,
                        op.blit_dst_level, op.blit_dst_slice, op.blit_depth,
                        op.blit_src_z, op.blit_dst_z);
                    note_encoder_closed();
                }
                break;
            case OpKind::DownloadTexture:
                close_open_pass();
                if (m_recorder && op.blit_src && op.blit_dst) {
                    m_recorder->ensure_begun();
                    m_recorder->blit_copy_texture_to_buffer(
                        op.blit_src, op.blit_src_level, op.blit_src_slice,
                        op.blit_src_x, op.blit_src_y, op.blit_src_z,
                        op.upload_width, op.upload_height, op.upload_depth,
                        op.blit_dst, op.upload_bytes_per_row,
                        op.upload_bytes_per_image, op.blit_dst_offset,
                        op.upload_options);
                    note_encoder_closed();
                }
                break;
            case OpKind::CopyBuffer:
                close_open_pass();
                if (m_recorder && op.blit_src && op.blit_dst &&
                    op.blit_size != 0) {
                    m_recorder->ensure_begun();
                    m_recorder->blit_copy_buffer(
                        op.blit_src, op.blit_src_offset, op.blit_dst,
                        op.blit_dst_offset, op.blit_size);
                    note_encoder_closed();
                }
                break;
            case OpKind::FillBuffer:
                close_open_pass();
                if (m_recorder && op.blit_dst && op.blit_size != 0) {
                    m_recorder->ensure_begun();
                    m_recorder->blit_fill_buffer(op.blit_dst,
                                                 op.blit_dst_offset,
                                                 op.blit_size, op.fill_value);
                    note_encoder_closed();
                }
                break;
            case OpKind::UploadTexture:
                close_open_pass();
                if (m_recorder && op.blit_src && op.blit_dst) {
                    m_recorder->ensure_begun();
                    m_recorder->blit_copy_buffer_to_texture(
                        op.blit_src, op.upload_bytes_per_row,
                        op.upload_bytes_per_image, op.upload_width,
                        op.upload_height, op.upload_depth, op.blit_dst,
                        op.blit_dst_level, op.blit_dst_slice, op.blit_dst_x,
                        op.blit_dst_y, op.upload_dst_z, op.upload_options,
                        op.blit_src_offset);
                    note_encoder_closed();
                }
                break;
            case OpKind::GenerateMips:
                close_open_pass();
                if (m_recorder && op.blit_src) {
                    m_recorder->ensure_begun();
                    m_recorder->blit_generate_mipmaps(op.blit_src);
                    note_encoder_closed();
                }
                break;
            case OpKind::Compute: {
                if (profile) frame_profile::add(frame_profile::Counter::EncodedDispatches);
                if (op.compute) {
                    previous_compute = encode_compute(*op.compute, previous_compute, keep_compute)
                        ? &*op.compute : nullptr;
                } else {
                    if (previous_compute) m_recorder->end_compute();
                    previous_compute = nullptr;
                }
                break;
            }
            case OpKind::Present:
                present = &op;
                break;
            case OpKind::SignalFence:
                // Close the open pass first: a signal means "everything recorded
                // before this is done", and an open pass is not done.
                // A fence op can be the first thing in a list; with no
                // command buffer begun the recorder dropped it silently.
                close_open_pass();
                m_recorder->ensure_begun();
                m_recorder->signal_event(op.fence_event, op.fence_value);
                break;
            case OpKind::WaitFence:
                close_open_pass();
                m_recorder->ensure_begun();
                m_recorder->wait_for_event(op.fence_event, op.fence_value);
                break;
            case OpKind::Timestamp:
                encode_op_timestamp(op);
                break;
            case OpKind::DebugMarker:
                encode_op_debug_marker(op);
                break;
            case OpKind::TileMapping:
                encode_op_tile_mapping(op, gpu_gen);
                break;
            case OpKind::TiledBarrier: {
                // A signal completes when everything before it has; a wait
                // holds everything after it: together, a full barrier.
                close_open_pass();
                auto& tiled = MetalTiled::instance();
                if (m_recorder && tiled.available()) {
                    void* const event = m_native_queue != nullptr ? m_barrier.event : tiled.event();
                    const u64 value =
                        m_native_queue != nullptr ? ++m_barrier.value : tiled.take_event_values();
                    m_recorder->ensure_begun();
                    m_recorder->signal_event(event, value);
                    m_recorder->wait_for_event(event, value);
                }
                break;
            }
            case OpKind::AttachmentBarrier:
                encode_op_attachment_barrier(op);
                break;
            case OpKind::OrderingBarrier:
                if (m_recorder) {
                    // An open pass that began after other encoders of its
                    // group waited for none of them: it ends, and the next
                    // pass waits.
                    if (m_open_pass != 0 &&
                        m_recorder->ordering_barrier_closes_open()) {
                        // VITREO_METAL_PRECISE_ATTACHMENT_BARRIERS: the open
                        // render encoder waits for those encoders' fences
                        // itself (ordering_wait_in_render) and stays open.
                        static const bool precise = switches::graphics_metal::
                            metal_precise_attachment_barriers.enabled();
                        const bool kept = precise &&
                            m_recorder->ordering_wait_in_render(op.fence_value == 1);
                        static const bool pass_break_diag =
                            switches::graphics_shared::metal_pass_break_diag.enabled();
                        if (pass_break_diag || profile) {
                            note_pass_break_reason(kept ? "kept:OrderingBarrier"
                                                        : "op:OrderingBarrier",
                                                   !kept);
                        }
                        if (!kept) close_open_pass();
                    }
                    m_recorder->ordering_barrier(op.fence_value == 1);
                    // Earlier encoders in the same ordering group can
                    // require a new compute encoder to wait for their fences.
                    if (previous_compute && !m_recorder->has_open_compute()) {
                        previous_compute = nullptr;
                    }
                }
                break;
            case OpKind::StageBarrier:
                if (m_recorder) {
                    m_recorder->stage_barrier(static_cast<u32>(op.fence_value & 0xFFu),
                                              static_cast<u32>(op.fence_value >> 8 & 0xFFu));
                    if (previous_compute && !m_recorder->has_open_compute()) {
                        previous_compute = nullptr;
                    }
                }
                break;
            case OpKind::Encode:
                close_open_pass();
                if (m_recorder && op.encode) {
                    m_recorder->ensure_begun();
                    // Its encoders carry no fences: everything before them
                    // completes first, and everything after waits for them.
                    m_recorder->ordering_full_barrier();
                    // Its encoders sample no timestamp: none of this
                    // command buffer binds after them.
                    m_recorder->note_unsampled_work();
                    op.encode(m_recorder->command_buffer_for_encoders());
                    m_recorder->ordering_full_barrier();
                    note_encoder_closed();
                }
                break;
            case OpKind::Exit:
                break;
            }
}

namespace {

/// Diagnostic: touch /tmp/vitreo-gpu-op-dump.<pid> and the next lists' operations,
/// in encode order, go to /tmp/vitreo-gpu-op-dump.<pid>.txt (the marker is
/// removed; kOpDumpLimit operations). Which copy or barrier separates two
/// render passes is only visible here: the GPU profile reports encoders.
constexpr u32 kOpDumpLimit = 12000;

std::FILE* op_dump_file() {
    static std::atomic<int> tick{0};
    if ((tick.fetch_add(1, std::memory_order_relaxed) & 63) != 0) return nullptr;
    char marker[64], path[72];
    std::snprintf(marker, sizeof(marker), "/tmp/vitreo-gpu-op-dump.%d", static_cast<int>(::getpid()));
    if (::access(marker, F_OK) != 0 || ::unlink(marker) != 0) return nullptr;
    std::snprintf(path, sizeof(path), "%s.txt", marker);
    return std::fopen(path, "w");
}

}  // namespace

void MetalSubmitQueue::dump_ops(const OpList& ops, u64 gpu_gen) {
    // Never destroyed: the encode thread still runs while the process exits.
    static std::mutex& mutex = *new std::mutex;
    static std::FILE* file = nullptr;
    static u32 written = 0;
    std::lock_guard lock(mutex);
    if (file == nullptr) {
        file = op_dump_file();
        if (file == nullptr) return;
        written = 0;
    }
    std::fprintf(file, "== list %llu, %zu ops\n", static_cast<unsigned long long>(gpu_gen), ops.size());
    const auto draw_line = [&](const CsDraw& d) {
        void* const state = metal_pipeline_state_of(d.pipeline);
        const char* label = state != nullptr
            ? [(__bridge id<MTLRenderPipelineState>)state label].UTF8String : nullptr;
        std::fprintf(file, "  Draw %s x%u verts %u idx %u", label != nullptr ? label : "?", d.repetitions,
                     d.vertex_count, d.index_count);
        for (usize i = 0; i < d.vs_descriptor_tables.size(); ++i) {
            if (d.vs_descriptor_tables[i] != nullptr) {
                std::fprintf(file, " vs%zu=%p+%zx", i, d.vs_descriptor_tables[i], d.vs_descriptor_offsets[i]);
            }
            if (d.ps_descriptor_tables[i] != nullptr) {
                std::fprintf(file, " ps%zu=%p+%zx", i, d.ps_descriptor_tables[i], d.ps_descriptor_offsets[i]);
            }
        }
        std::fprintf(file, " resident %zu (read %u) writes %s%zu wd%d ws%d\n", d.residency().size(),
                     d.resident_read_count, d.write_ranges_known ? "" : "?", d.write_ranges.size(),
                     d.writes_depth, d.writes_stencil);
    };
    for (const Op& op : ops) {
        ++written;
        switch (op.kind) {
        case OpKind::BeginPass:
            if (!op.begin) break;
            std::fprintf(file, "BeginPass colors %u", op.begin->color_count);
            for (u32 i = 0; i < op.begin->color_count && i < op.begin->colors.size(); ++i) {
                std::fprintf(file, " %p", op.begin->colors[i]);
            }
            std::fprintf(file, " depth %p clear %x/%d%d preserve %d vis %p\n", op.begin->depth,
                         op.begin->color_clear_mask, op.begin->clear_depth, op.begin->clear_stencil,
                         op.begin->preserve, op.begin->visibility_buffer);
            break;
        case OpKind::EndPass: std::fprintf(file, "EndPass\n"); break;
        case OpKind::Draw:
            if (op.draw) draw_line(*op.draw);
            break;
        case OpKind::DrawRun: std::fprintf(file, "  DrawRun %u\n", op.run_draws); break;
        case OpKind::CopyBuffer:
            std::fprintf(file, "CopyBuffer %p+%zx -> %p+%zx bytes %zu\n", op.blit_src, op.blit_src_offset,
                         op.blit_dst, op.blit_dst_offset, op.blit_size);
            break;
        case OpKind::FillBuffer:
            std::fprintf(file, "FillBuffer %p+%zx bytes %zu value %u\n", op.blit_dst, op.blit_dst_offset,
                         op.blit_size, op.fill_value);
            break;
        case OpKind::BlitRegion:
            std::fprintf(file, "BlitRegion %p -> %p %ux%u\n", op.blit_src, op.blit_dst, op.width, op.height);
            break;
        case OpKind::Compute:
            if (op.compute) {
                // Waits for a pipeline still compiling in the background.
                void* const state = metal_pipeline_state_of(op.compute->pipeline);
                const char* const label = state != nullptr
                    ? [(__bridge id<MTLComputePipelineState>)state label].UTF8String : nullptr;
                std::fprintf(file, "Compute %s", label != nullptr ? label : "?");
                if (op.compute->indirect_args != nullptr) {
                    std::fprintf(file, " indirect %p+%zx", op.compute->indirect_args, op.compute->indirect_offset);
                } else {
                    std::fprintf(file, " groups %ux%ux%u", op.compute->gx, op.compute->gy, op.compute->gz);
                }
                std::fprintf(file, "%s\n", op.compute->explicit_order ? "" : " in turn");
            }
            break;
        case OpKind::AttachmentBarrier: std::fprintf(file, "AttachmentBarrier %p\n", op.blit_src); break;
        case OpKind::OrderingBarrier: std::fprintf(file, "OrderingBarrier\n"); break;
        case OpKind::StageBarrier:
            std::fprintf(file, "StageBarrier %llx -> %llx\n", static_cast<unsigned long long>(op.fence_value & 0xFFu),
                         static_cast<unsigned long long>(op.fence_value >> 8 & 0xFFu));
            break;
        default: std::fprintf(file, "op kind %u\n", static_cast<unsigned>(op.kind)); break;
        }
    }
    if (written >= kOpDumpLimit) {
        std::fclose(file);
        file = nullptr;
    }
}

void MetalSubmitQueue::encode_draws(OpList& ops, u64 gpu_gen) {
    // VITREO_D3D12_PROFILE: the worker's time for this list.
    frame_profile::Scope profile_encode(frame_profile::Time::Encode);
    const bool profile = frame_profile::enabled();
    @autoreleasepool {
        if (!m_recorder) {
            m_recorder = std::make_unique<MetalCommandRecorder>(
                native_queue());
        }
        m_list_committed = false;
        // delta-record: every list starts from its first keyframe.
        m_delta_valid = false;
        // Index-clamp shadows hold for this list only: work of other lists
        // (encoded on other lanes) may have written the argument buffers.
        clamp_cache_clear();
        m_preclamp_end_valid = false;
        std::vector<u32> store_color_masks;
        std::vector<char> store_depth_flags;
        dump_ops(ops, gpu_gen);
        plan_depth_free(ops);
        plan_store_elision(ops, store_color_masks, store_depth_flags);
        if (profile) {
            // VITREO_D3D12_PROFILE: depth-free passes, every 5 s.
            static std::atomic<i64> last_report{0};
            const i64 now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
            i64 last = last_report.load(std::memory_order_relaxed);
            if (now_ms - last >= 5000 &&
                last_report.compare_exchange_strong(last, now_ms)) {
                static u64 seen[4]{};
                const u64 now_counts[4]{m_depth_free_planned.load(),
                                        m_depth_passes_planned.load(),
                                        m_depth_free_encoders.load(),
                                        m_depth_free_fallbacks.load()};
                std::fprintf(stderr,
                             "[metal-depth-free] planned %llu of %llu depth passes, "
                             "encoders %llu, fallbacks %llu (last 5 s)\n",
                             static_cast<unsigned long long>(now_counts[0] - seen[0]),
                             static_cast<unsigned long long>(now_counts[1] - seen[1]),
                             static_cast<unsigned long long>(now_counts[2] - seen[2]),
                             static_cast<unsigned long long>(now_counts[3] - seen[3]));
                for (int i = 0; i < 4; ++i) seen[i] = now_counts[i];
            }
        }
        u32 store_begin = 0;
        const Op* present = nullptr;
        static const bool pass_break_diag =
            switches::graphics_shared::metal_pass_break_diag.enabled();
        // Counted here, published once after the list (begin_passes_encoded).
        u64 begins = 0;
        u64 ends = 0;
        const CsCompute* previous_compute = nullptr;
        const bool batch_compute = compute_batch_enabled();
        const bool batch_ordering = batch_compute &&
            switches::graphics_metal::metal_compute_batch_barriers.enabled();
        const auto compute_compatible_barrier = [batch_ordering](OpKind kind) {
            // A live compute encoder has already closed any render pass.
            // A frontend can still emit that pass's attachment barrier
            // before emitting its resource ordering barrier.
            return batch_ordering &&
                (kind == OpKind::OrderingBarrier || kind == OpKind::StageBarrier ||
                 kind == OpKind::AttachmentBarrier);
        };
        static const bool fold_blits =
            switches::graphics_metal::metal_fold_blits.enabled();
        const auto foldable_blit = [](const Op& o) {
            if (!fold_blits || o.blit_dst == nullptr || o.blit_size == 0 ||
                o.blit_size > kFoldBlitMaxBytes) {
                return false;
            }
            return o.kind == OpKind::FillBuffer ||
                   (o.kind == OpKind::CopyBuffer && o.blit_src != nullptr);
        };
        m_encode_end = ops.end();
        m_encode_cursor_valid = true;
        OpList::difference_type position = 0;
        for (auto it = ops.begin(); it != ops.end(); ++it, ++position) {
            Op& op = *it;
            m_recorder->expect_timestamps(position < m_timestamp_ops_end);
            m_encode_cursor = it;
            // A small copy or fill between dispatches runs in the open
            // compute encoder (lever 2a): one encoder boundary fewer.
            if (previous_compute &&
                (op.kind == OpKind::CopyBuffer || op.kind == OpKind::FillBuffer) &&
                fold_buffer_blit(op)) {
                continue;
            }
            if (previous_compute && op.kind != OpKind::Compute &&
                !compute_compatible_barrier(op.kind)) {
                m_recorder->end_compute();
                previous_compute = nullptr;
            }
            if (pass_break_diag || profile) note_pass_break(op);
            const u32 store_index = store_begin;
            if (op.kind == OpKind::BeginPass && op.begin &&
                op.begin->discard_only) {
                // Never encoded (plan_store_elision applied it): it closes
                // nothing and builds no index-clamp shadows.
                ++store_begin;
            } else if (op.kind == OpKind::BeginPass) {
                ++store_begin;
                // A BeginPass that cannot continue the open encoder closes it
                // (encode_op_begin_pass). Closing it here first lets the
                // index-clamp shadows of the new encoder's draws be built
                // before it opens (index_clamp.mm) instead of splitting it.
                // Past the list's last draw a clamp serves there is nothing
                // to look for.
                const bool clamps = position < m_clamp_ops_end;
                if (!clamps) m_preclamp_end_valid = false;
                if (op.begin && m_open_pass != 0 &&
                    !diagnostics::ab_cycle_off("index-clamp-continue")) {
                    // A pass that would continue the open encoder past where
                    // its preclamp scan stopped (a barrier, a copy...) has
                    // draws nothing built shadows for: one boundary here
                    // instead of a close-clamp-reopen per draw.
                    const bool uncovered = m_preclamp_end_valid && it >= m_preclamp_end &&
                        m_open_begin != nullptr &&
                        segment_wants_preclamp(std::next(it), ops.end(), *m_open_begin);
                    if (!can_continue_pass(*op.begin) || uncovered) close_open_pass();
                }
                if (clamps) {
                    preclamp_pass(std::next(it), ops.end(),
                                  op.begin ? &*op.begin : nullptr);
                }
            }
            bool keep = false;
            if (batch_compute && op.kind == OpKind::Compute) {
                auto next = std::next(it);
                while (next != ops.end() &&
                       (compute_compatible_barrier(next->kind) ||
                        foldable_blit(*next))) {
                    ++next;
                }
                // encode_compute emits the in-encoder memory barrier before
                // the next dispatch. Other operation kinds keep their native
                // encoder boundary.
                keep = next != ops.end() && next->kind == OpKind::Compute &&
                    next->compute && next->compute->pipeline != nullptr;
            }
            // A barrier inside a compute batch orders the dispatches after it
            // (encode_compute's memory barrier).
            if (previous_compute && compute_compatible_barrier(op.kind)) {
                m_compute_barrier_pending = true;
            }
            encode_op(op, gpu_gen, previous_compute, present, keep,
                store_index < store_color_masks.size() ? store_color_masks[store_index] : 0,
                store_index < store_depth_flags.size() && store_depth_flags[store_index] != 0,
                begins, ends);
        }
        m_encode_cursor_valid = false;
        if (previous_compute) m_recorder->end_compute();
        close_open_pass();
        m_recorder->expect_timestamps(true);
        // The list's ops are released once it is encoded: a pass still open
        // (its EndPass is in a later list) keeps its descriptor here.
        if (!m_live_passes.empty()) [[unlikely]] carry_live_passes();
        const bool has_carries = !m_list_carries.empty();
        if (has_carries) [[unlikely]] {
            std::lock_guard<std::mutex> lock(m_carry_mu);
            m_carries.emplace_back(gpu_gen, std::move(m_list_carries));
            m_list_carries.clear();
            m_carry_lists.fetch_add(1, std::memory_order_release);
        }
        if (begins != 0) {
            m_begin_passes_encoded.fetch_add(begins, std::memory_order_relaxed);
        }
        if (ends != 0) {
            m_end_passes_encoded.fetch_add(ends, std::memory_order_relaxed);
        }
        if (present != nullptr) stage_present(*present);
        // An independent list's completion stands for those before it.
        const bool independent = m_native_queue != nullptr;
        const bool host_only = gpu_gen != 0 && !m_lane && !independent && !m_list_committed &&
            present == nullptr && !has_carries && m_recorder &&
            !m_recorder->has_command_buffer() &&
            switches::graphics_metal::metal_retire_host_only_lists.enabled() &&
            !MetalResidency::instance().has_pending_removals();
        if (m_recorder && !m_recorder->has_command_buffer() && !host_only) {
            // A generation with no newly encoded GPU commands can still
            // follow an earlier GPU-incomplete generation. Its completion
            // must be ordered on the Metal queue: advancing m_gpu_gen from
            // the CPU would make waits for the earlier generation succeed
            // before its IOSurface writes are visible in another process.
            // This also covers mid-frame flushes committed above.
            m_recorder->ensure_begun();
        }
        if (host_only) {
            if (profile) frame_profile::add(frame_profile::Counter::HostOnlyLists);
            retire_host_only_list(gpu_gen);
        } else if (m_recorder && m_recorder->has_command_buffer()) {
            // Worker must not waitUntilCompleted here: a park-load CB is
            // huge, and blocking this thread on the GPU deadlocks Present
            // behind nextDrawable and has aborted the process.
            void (*completed)(u64) = [](u64 gen) { MetalSubmitQueue::instance().list_completed(gen); };
            if (independent) {
                completed = [](u64 gen) { MetalSubmitQueue::instance().independent_completed(gen); };
            }
            m_recorder->commit_with_handler(completed, gpu_gen);
        } else if (independent) {
            instance().independent_completed(gpu_gen);
        } else {
            list_completed(gpu_gen);
        }
        m_encoders_since_commit = 0;
        m_list_committed = false;
        if (m_recorder) {
            m_recorder->recycle_constant_slabs_after_present();
        }
        // The worker's root memo lives for a frame: it is released by the
        // list that presents, or after kRootMemoLists lists without one. A
        // lane or any other thread releases it with its list, so no idle
        // thread keeps resources the guest has freed.
        constexpr u32 kRootMemoLists = 256;
        static thread_local u32 lists_since_flush = 0;
        if (m_lane || present != nullptr || ++lists_since_flush >= kRootMemoLists ||
            std::this_thread::get_id() != m_thread.get_id()) {
            encode_root_memo().flush();
            lists_since_flush = 0;
        }
    }
}

} // namespace vitreo::graphics
