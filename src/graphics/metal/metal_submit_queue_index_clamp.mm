// SPDX-License-Identifier: LGPL-2.1-only
/// @file metal_submit_queue_index_clamp.mm
/// @brief Indexed indirect draws read past their index buffer as zeros.
///
/// D3D11.3 8.19 (and D3D12's input assembler): an index fetched beyond the
/// bound index buffer reads 0, so a primitive made only of such indices is
/// degenerate and draws nothing. A GPU-driven renderer can rely on that: AC
/// Syndicate issues DrawIndexedInstancedIndirect records whose
/// StartIndexLocation (~12M) belongs to its 128 MB index buffer while a 4 MB
/// one is bound; Windows draws nothing for them. Metal fetches whatever
/// memory lies past the buffer, so those draws became screen-wide slivers.
///
/// The counts are written by the GPU, so the clamp runs on the GPU, in stream
/// order. Each pass normalizes only the indexed indirect records it issues,
/// packing them into an argument slab. Leading draws are normalized before
/// opening the render encoder, up to a draw whose argument buffer an earlier
/// draw may write (draw_may_write_range: the byte ranges its UAV bindings
/// and written descriptor tables reach, not merely "binds a u# table"). A
/// draw that may write an argument record invalidates its shadows; a subsequent
/// miss closes the encoder, builds the rest of the list from the missing
/// draw on (within a DrawRun, from the record being encoded), and reopens
/// it with its existing contents.
///
/// Deviation from D3D11, recorded: a primitive that straddles the end (some
/// indices inside, some past it) is dropped here; D3D11 draws it with the
/// missing indices as 0. Every primitive wholly past the end is degenerate on
/// both. The index limit is the index MTLBuffer's length from the binding's
/// offset, which for a buffer living in a pooled slab can exceed the D3D
/// buffer; such a buffer is a small dynamic one, never a GPU-written one.

#import <Metal/Metal.h>

#include "graphics/common/frame_profile.hpp"
#include "graphics/metal/metal_internal_pipeline.hpp"
#include "graphics/metal/metal_command.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_submit_queue_internal.hpp"

#include <vitreo/ab_cycle.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

namespace vitreo::graphics {

namespace {

// The generated shader and clamp share the five-word indexed draw ABI.
using IndexedArgs = MTLDrawIndexedPrimitivesIndirectArguments;
static_assert(offsetof(IndexedArgs, indexCount) == 0u * sizeof(u32));
static_assert(offsetof(IndexedArgs, instanceCount) == 1u * sizeof(u32));
static_assert(offsetof(IndexedArgs, indexStart) == 2u * sizeof(u32));
static_assert(offsetof(IndexedArgs, baseVertex) == 3u * sizeof(u32));
static_assert(offsetof(IndexedArgs, baseInstance) == 4u * sizeof(u32));
static_assert(sizeof(IndexedArgs) == 5u * sizeof(u32));
constexpr u32 kArgsRecordBytes = sizeof(IndexedArgs);

const char* const kClampMsl = R"msl(
#include <metal_stdlib>
using namespace metal;
struct VitreoClampParams {
    ulong source_word;
    ulong source_step;
    uint shadow_word;
    uint records;
    uint limit;
    uint multiple;
};
inline void clamp_record(device const uint* src, device uint* dst, uint shadow_word,
                         uint i, ulong w, uint limit, uint multiple) {
    const ulong out = shadow_word + ulong(i) * 5u;
    const uint count = src[w];
    const uint start = src[w + 2u];
    uint clamped = 0u;
    if (start < limit) {
        const uint room = limit - start;
        clamped = count <= room ? count : room - room % multiple;
    }
    dst[out] = clamped;
    dst[out + 1u] = src[w + 1u];
    dst[out + 2u] = start;
    dst[out + 3u] = src[w + 3u];
    dst[out + 4u] = src[w + 4u];
}
kernel void vitreo_clamp_indexed_indirect(device const uint* src [[buffer(0)]],
                                         device uint* dst [[buffer(1)]],
                                         constant VitreoClampParams& p [[buffer(2)]],
                                         uint i [[thread_position_in_grid]]) {
    if (i < p.records) {
        clamp_record(src, dst, p.shadow_word, i, p.source_word + ulong(i) * p.source_step,
                     p.limit, p.multiple);
    }
}
kernel void vitreo_clamp_scattered_indirect(device const uint* src [[buffer(0)]],
                                           device uint* dst [[buffer(1)]],
                                           constant VitreoClampParams& p [[buffer(2)]],
                                           device const ulong* offsets [[buffer(3)]],
                                           uint i [[thread_position_in_grid]]) {
    if (i < p.records) {
        clamp_record(src, dst, p.shadow_word, i, offsets[i] / sizeof(uint), p.limit, p.multiple);
    }
}
struct VitreoListedRecord {
    ulong source_byte;
    uint limit;
    uint multiple;
};
kernel void vitreo_clamp_listed_indirect(device const uint* src [[buffer(0)]],
                                        device uint* dst [[buffer(1)]],
                                        constant VitreoClampParams& p [[buffer(2)]],
                                        device const VitreoListedRecord* list [[buffer(3)]],
                                        uint i [[thread_position_in_grid]]) {
    if (i < p.records) {
        const VitreoListedRecord r = list[i];
        clamp_record(src, dst, p.shadow_word, i, r.source_byte / sizeof(uint), r.limit, r.multiple);
    }
}
)msl";

struct ClampParams {
    u64 source_word;
    u64 source_step;
    u32 shadow_word;
    u32 records;
    u32 limit;
    u32 multiple;
};

/// vitreo_clamp_listed_indirect's worklist entry (VitreoListedRecord).
struct ListedRecord {
    u64 source_byte;
    u32 limit;
    u32 multiple;
};
static_assert(sizeof(ListedRecord) == 16);

// Each command buffer bump-allocates from its own private slab.
constexpr usize kClampSlabBytes = 64 * 1024;
constexpr usize kFreeClampSlabs = 8;
constexpr usize kMinimumScatteredRecords = 8;

struct ClampSlabPool {
    std::mutex mutex;
    std::vector<void*> available;
};

ClampSlabPool& clamp_slab_pool(bool untracked) {
    // Native Metal completion handlers can still run at process shutdown.
    static auto* pools = new ClampSlabPool[2];
    return pools[untracked ? 1 : 0];
}

/// @p untracked: only the recorder's fences order what writes and reads it.
id<MTLBuffer> new_clamp_buffer(id<MTLDevice> device, usize bytes, bool untracked) {
    const MTLResourceOptions tracking =
        untracked ? MTLResourceHazardTrackingModeUntracked : MTLResourceHazardTrackingModeDefault;
    return [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate | tracking];
}

/// A shadow buffer and the command buffers that may still read it: the
/// queue's cache holds one use, each command buffer that encodes against
/// it another. A pooled slab goes back to the pool once the last use ends,
/// so a later command buffer still reading shadows built in an earlier one
/// keeps the slab from being handed out and overwritten under it.
struct ClampLease {
    void* buffer{nullptr};  ///< retained id<MTLBuffer>
    bool pooled{false};
    bool untracked{false};
    std::atomic<u32> users{1};
};

void release_clamp_lease(ClampLease* lease) {
    if (lease->users.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    if (lease->pooled) {
        auto& free = clamp_slab_pool(lease->untracked);
        std::lock_guard lock(free.mutex);
        if (free.available.size() < kFreeClampSlabs) {
            free.available.push_back(lease->buffer);
            lease->buffer = nullptr;
        }
    }
    if (lease->buffer != nullptr) CFRelease(lease->buffer);
    delete lease;
}

/// One more use of @p lease, ending when @p command_buffer completes.
void hold_clamp_lease(ClampLease* lease, id<MTLCommandBuffer> command_buffer) {
    lease->users.fetch_add(1, std::memory_order_relaxed);
    [command_buffer addCompletedHandler:^(id<MTLCommandBuffer>) {
        release_clamp_lease(lease);
    }];
}

/// A lease (the queue's use and @p command_buffer's) on @p buffer, a +1
/// reference it takes over; null when @p buffer is.
ClampLease* lease_clamp_buffer(void* buffer, bool pooled, id<MTLCommandBuffer> command_buffer) {
    if (buffer == nullptr) return nullptr;
    auto* lease = new ClampLease;
    lease->buffer = buffer;
    lease->pooled = pooled;
    hold_clamp_lease(lease, command_buffer);
    return lease;
}

ClampLease* acquire_clamp_slab(id<MTLCommandBuffer> command_buffer, bool untracked) {
    auto& pool = clamp_slab_pool(untracked);
    void* slab = nullptr;
    {
        std::lock_guard lock(pool.mutex);
        if (!pool.available.empty()) {
            slab = pool.available.back();
            pool.available.pop_back();
        }
    }
    if (slab == nullptr) {
        id<MTLBuffer> made = new_clamp_buffer(command_buffer.device, kClampSlabBytes, untracked);
        slab = made != nil ? (__bridge_retained void*)made : nullptr;
    }
    ClampLease* const lease = lease_clamp_buffer(slab, true, command_buffer);
    if (lease != nullptr) lease->untracked = untracked;
    return lease;
}

enum class ClampKernel : u8 { Strided, Scattered, Listed };

void* clamp_pipeline(ClampKernel kernel = ClampKernel::Strided) {
    static void* pipelines[3]{};
    static std::once_flag once[3];
    const auto which = static_cast<usize>(kernel);
    std::call_once(once[which], [kernel, which] {
        @autoreleasepool {
            id<MTLDevice> device =
                (__bridge id<MTLDevice>)MetalDevice::instance().device_ptr();
            if (device == nil) return;
            NSError* error = nil;
            id<MTLLibrary> library =
                [device newLibraryWithSource:@(kClampMsl) options:nil error:&error];
            id<MTLFunction> function =
                [library newFunctionWithName:kernel == ClampKernel::Scattered
                                                  ? @"vitreo_clamp_scattered_indirect"
                                              : kernel == ClampKernel::Listed
                                                  ? @"vitreo_clamp_listed_indirect"
                                                  : @"vitreo_clamp_indexed_indirect"];
            id<MTLComputePipelineState> state =
                function != nil
                    ? new_internal_compute_pipeline(device, function, &error)
                    : nil;
            if (state == nil) {
                std::fprintf(stderr,
                             "[vitreo] UNIMPLEMENTED d3d11!DrawIndexedInstancedIndirect: "
                             "the index-clamp kernel did not compile (%s); indices past "
                             "the index buffer are not read as 0\n",
                             error ? error.localizedDescription.UTF8String : "?");
                return;
            }
            pipelines[which] = (__bridge_retained void*)state;
        }
    });
    return pipelines[which];
}

[[nodiscard]] u32 indices_per_primitive(u32 primitive) {
    switch (static_cast<MTLPrimitiveType>(primitive)) {
    case MTLPrimitiveTypeTriangle: return 3;
    case MTLPrimitiveTypeLine: return 2;
    default: return 1;  // points and strips
    }
}

[[nodiscard]] u64 clamp_index_limit(const CsDraw& draw) {
    id<MTLBuffer> index = (__bridge id<MTLBuffer>)draw.index_buffer;
    const u64 index_bytes = draw.index_type == MTLIndexTypeUInt16 ? 2u : 4u;
    const u64 length = index.length;
    return length > draw.index_offset ? (length - draw.index_offset) / index_bytes : 0u;
}

void note_clamp_work(u32 count, usize backing_bytes) {
    if (!frame_profile::enabled()) return;
    frame_profile::add(frame_profile::Counter::IndexClampDispatches);
    frame_profile::add(frame_profile::Counter::IndexClampRecords, count);
    frame_profile::add(frame_profile::Counter::IndexClampBackingBytes, backing_bytes);
    frame_profile::add(frame_profile::Counter::IndexClampIssuedBytes,
                       static_cast<u64>(count) * kArgsRecordBytes);
}

constexpr u64 kToEnd = ~u64{0};

/// The bytes a UAV texture writes: a typed-buffer view is one row over
/// [bufferOffset, + bufferBytesPerRow) of its storage
/// (newTextureWithDescriptor:offset:bytesPerRow:). A buffer-backed texture of
/// another shape, or a view of one, counts from its offset (or the whole
/// storage) to the end. Null buffer for a texture with storage of its own.
[[nodiscard]] BufferWriteRange texture_write_range(void* texture) {
    id<MTLTexture> t = (__bridge id<MTLTexture>)texture;
    if (id<MTLBuffer> storage = t.buffer) {
        const u64 begin = static_cast<u64>(t.bufferOffset);
        if (t.textureType == MTLTextureTypeTextureBuffer && t.bufferBytesPerRow != 0) {
            return {(__bridge void*)storage, begin, begin + static_cast<u64>(t.bufferBytesPerRow)};
        }
        return {(__bridge void*)storage, begin, kToEnd};
    }
    for (int depth = 0; t != nil && depth < 4; ++depth) {
        t = t.parentTexture;
        if (t != nil && t.buffer != nil) return {(__bridge void*)t.buffer, 0, kToEnd};
    }
    return {};
}

enum class WriteVisit : u8 {
    Done,     ///< every range the draw may write was visited
    Stopped,  ///< the visitor asked to stop
    Any,      ///< the draw may write any buffer
};

/// Calls @p visit(const BufferWriteRange&) -> bool (true stops) for each
/// byte range of an MTLBuffer @p draw may write:
/// - its u# buffers from their bound offset on (a view reaches no byte
///   below its offset; its length is not recorded),
/// - its UAV counters (one word each) and statistics record,
/// - its typed-buffer UAV textures' storage windows,
/// - what its written descriptor tables reach: CsDraw::write_ranges, each
///   bound view's window of its buffer, or where those are not known, every
///   buffer in the written half of its residency, whole.
/// Any when that cannot be named: a writable heap-window token (the heap's
/// whole log).
///
/// A u# table that reaches nothing writes nothing. A table with explicit
/// ordering carries no residency, and its frontend orders every write
/// before a later indirect read with an ordering barrier, which stales every
/// shadow (encode_op).
template <class Visit>
[[nodiscard]] WriteVisit visit_buffer_writes(const CsDraw& draw, Visit&& visit) {
    // Everything in its tables, whose writes barriers order.
    if (draw.resources_in_tables && draw.write_ranges_known && draw.write_ranges.empty() &&
        draw.resident_logs.empty()) return WriteVisit::Done;
    const auto resident = draw.residency();
    const usize read_n = std::min<usize>(draw.resident_read_count, resident.size());
    bool writable_log = false;
    for (const MetalResidentToken& token : draw.resident_logs) writable_log |= token.writable;
    // The common draw writes nothing: no u# binding, no written residency.
    if (!draw_writes(draw) && read_n == resident.size() && !writable_log) return WriteVisit::Done;
    if (writable_log) return WriteVisit::Any;
    for (usize i = 0; i < draw.ps_uav_buffer.size(); ++i) {
        if (draw.ps_uav_buffer[i] == nullptr) continue;
        if (visit(BufferWriteRange{draw.ps_uav_buffer[i], draw.ps_uav_buffer_off[i], kToEnd})) {
            return WriteVisit::Stopped;
        }
    }
    for (usize i = 0; i < draw.ps_uav_counter.size(); ++i) {
        if (draw.ps_uav_counter[i] == nullptr) continue;
        const u64 at = draw.ps_uav_counter_off[i];
        if (visit(BufferWriteRange{draw.ps_uav_counter[i], at, at + sizeof(u32)})) {
            return WriteVisit::Stopped;
        }
    }
    if (draw.ps_statistics != nullptr &&
        visit(BufferWriteRange{draw.ps_statistics, draw.ps_statistics_off, kToEnd})) {
        return WriteVisit::Stopped;
    }
    for (usize i = draw.uav_texture_base; i < draw.textures.size(); ++i) {
        if (draw.textures[i] == nullptr) continue;
        const BufferWriteRange range = texture_write_range(draw.textures[i]);
        if (range.buffer != nullptr && visit(range)) return WriteVisit::Stopped;
    }
    if (draw.write_ranges_known) {
        for (const BufferWriteRange& range : draw.write_ranges) {
            if (range.buffer != nullptr && visit(range)) return WriteVisit::Stopped;
        }
        return WriteVisit::Done;
    }
    // A zero read count (no read-only entries, or a split nobody made)
    // leaves every entry in the written half: the residency is still all
    // the tables reach, so that is exact for the one and conservative for
    // the other.
    for (usize i = read_n; i < resident.size(); ++i) {
        if (resident[i] != nullptr && visit(BufferWriteRange{resident[i], 0, kToEnd})) {
            return WriteVisit::Stopped;
        }
    }
    return WriteVisit::Done;
}

[[nodiscard]] bool overlaps(const BufferWriteRange& range, void* buffer, u64 begin, u64 end) {
    return range.buffer == buffer && range.begin < end && begin < range.end;
}

/// Adds the ranges @p draw may write to @p written. False when it may write
/// any buffer.
[[nodiscard]] bool collect_buffer_writes(const CsDraw& draw, std::vector<BufferWriteRange>& written) {
    return visit_buffer_writes(draw, [&](const BufferWriteRange& range) {
               if (std::find(written.begin(), written.end(), range) == written.end()) {
                   written.push_back(range);
               }
               return false;
           }) != WriteVisit::Any;
}

/// The bytes of its argument buffer @p draw's records occupy: one record,
/// or every repetition's when they step through the buffer.
struct RecordSpan {
    u64 begin{0};
    u64 end{0};
};
[[nodiscard]] RecordSpan record_span(const CsDraw& draw) {
    const u64 begin = draw.indirect_offset;
    const u64 steps = draw.indirect_stride != 0 && draw.repetitions > 1u ? draw.repetitions - 1u : 0u;
    const u64 tail = steps * static_cast<u64>(draw.indirect_stride);
    return {begin, begin + tail + kArgsRecordBytes};
}

/// Running record of what the draws a scan has passed may write.
struct ScanWrites {
    std::vector<BufferWriteRange> ranges;
    bool any{false};
    void note(const CsDraw& draw) {
        if (!any && !collect_buffer_writes(draw, ranges)) any = true;
    }
    [[nodiscard]] bool may_have_written(void* buffer, u64 begin, u64 end) const {
        if (any) return true;
        for (const BufferWriteRange& range : ranges) {
            if (overlaps(range, buffer, begin, end)) return true;
        }
        return false;
    }
    /// Whether a draw scanned so far may have written a record of @p draw.
    [[nodiscard]] bool may_have_written(const CsDraw& draw) const {
        const RecordSpan span = record_span(draw);
        return may_have_written(draw.indirect_args, span.begin, span.end);
    }
};

}  // namespace

bool draw_may_write_range(const CsDraw& draw, void* native_buffer, u64 begin, u64 end) {
    if (native_buffer == nullptr || begin >= end) return false;
    return visit_buffer_writes(draw, [&](const BufferWriteRange& range) {
               return overlaps(range, native_buffer, begin, end);
           }) != WriteVisit::Done;
}

bool draw_rewrites_own_records(const CsDraw& draw) {
    if (!clamp_candidate(draw) || draw.repetitions <= 1u) return false;
    const RecordSpan span = record_span(draw);
    return draw_may_write_range(draw, draw.indirect_args, span.begin, span.end);
}

void MetalSubmitQueue::clamp_note_args(void* args) {
    if (std::find(m_clamp_cache_args.begin(), m_clamp_cache_args.end(), args) ==
        m_clamp_cache_args.end()) {
        m_clamp_cache_args.push_back(args);
    }
}

void MetalSubmitQueue::clamp_note_draw_writes(const CsDraw& draw) {
    // A draw that may write an argument record stales the shadows built
    // from it: its own read came first, a later draw must read the new
    // record. Shadows of records it cannot reach stay valid -- other
    // buffers, and other windows of the same one (a D3D12 heap holds many
    // resources in one MTLBuffer).
    std::vector<BufferWriteRange> written;
    bool any = false;
    bool collected = false;
    for (usize i = 0; i < m_clamp_cache_args.size();) {
        void* const args = m_clamp_cache_args[i];
        if (!draw_may_write_range(draw, args, 0, kToEnd)) {
            ++i;
            continue;
        }
        if (!collected) {
            any = !collect_buffer_writes(draw, written);
            collected = true;
        }
        const auto hit = [&](u64 begin, u64 end) {
            if (any) return true;
            for (const BufferWriteRange& range : written) {
                if (overlaps(range, args, begin, end)) return true;
            }
            return false;
        };
        bool live = false;
        for (ClampShadow& entry : m_clamp_cache) {
            if (entry.args != args || entry.epoch == 0) continue;
            const u64 end = entry.first + static_cast<u64>(entry.count - 1u) * entry.stride + kArgsRecordBytes;
            if (hit(entry.first, end)) entry.epoch = 0;
            else live = true;
        }
        for (ScatteredClampShadow& entry : m_clamp_scattered) {
            if (entry.args != args || entry.epoch == 0 || entry.offsets.empty()) continue;
            if (hit(entry.offsets.front(), entry.offsets.back() + kArgsRecordBytes)) entry.epoch = 0;
            else live = true;
        }
        if (live) {
            ++i;
            continue;
        }
        m_clamp_cache_args[i] = m_clamp_cache_args.back();
        m_clamp_cache_args.pop_back();
    }
}

void MetalSubmitQueue::clamp_cache_clear() {
    m_clamp_cleared_by_cb = false;
    m_clamp_cache.clear();
    m_clamp_cache_next = 0;
    m_clamp_scattered.clear();
    m_clamp_cache_args.clear();
}

void MetalSubmitQueue::clamp_arena_clear() {
    clamp_cache_clear();
    for (void* lease : m_clamp_leases) release_clamp_lease(static_cast<ClampLease*>(lease));
    m_clamp_leases.clear();
    m_clamp_slabs = {};
    m_clamp_command_buffer_serial = 0;
}

void MetalSubmitQueue::clamp_follow_command_buffer() {
    // A shadow is a buffer a command buffer reads: the cache outlives the
    // command buffer it was built in only if its buffers stay leased to the
    // ones encoding against them. The encoder commits every
    // kMaxEncodersPerCommit encoders; dropping the cache there made every
    // later draw of the open pass clamp (and split the pass) on its own.
    const u64 serial = m_recorder->command_buffer_serial();
    if (serial != 0 && serial == m_clamp_command_buffer_serial) return;
    // Nothing cached (a new list cleared it): nothing worth carrying, and
    // the leases go back rather than following every command buffer.
    if ((m_clamp_cache.empty() && m_clamp_scattered.empty()) ||
        diagnostics::ab_cycle_off("index-clamp-continue")) {
        const bool dropped = !m_clamp_cache.empty();
        clamp_arena_clear();
        if (frame_profile::enabled()) [[unlikely]] m_clamp_cleared_by_cb = dropped;
        return;
    }
    m_recorder->ensure_begun();
    id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)m_recorder->command_buffer();
    const u64 current = m_recorder->command_buffer_serial();
    if (cb == nil || current == 0) {
        const bool dropped = !m_clamp_cache.empty();
        clamp_arena_clear();
        if (frame_profile::enabled()) [[unlikely]] m_clamp_cleared_by_cb = dropped;
        return;
    }
    if (current == m_clamp_command_buffer_serial) return;
    for (void* lease : m_clamp_leases) hold_clamp_lease(static_cast<ClampLease*>(lease), cb);
    m_clamp_command_buffer_serial = current;
}

MetalSubmitQueue::ClampView MetalSubmitQueue::reserve_clamp_slab(void* native_cb, usize bytes) {
    const bool untracked = m_clamp_access.has_value();
    ClampSlab& slab = m_clamp_slabs[untracked ? 1 : 0];
    if (slab.buffer == nullptr || bytes > kClampSlabBytes - slab.used) {
        ClampLease* lease = acquire_clamp_slab((__bridge id<MTLCommandBuffer>)native_cb, untracked);
        if (lease != nullptr) m_clamp_leases.push_back(lease);
        slab = {lease != nullptr ? lease->buffer : nullptr, 0};
    }
    if (slab.buffer == nullptr) return {};
    const ClampView view{slab.buffer, slab.used, kArgsRecordBytes};
    slab.used += bytes;
    return view;
}

/// While one lives, the clamp kernels encoded belong to pass @p open.
class MetalSubmitQueue::ClampAccess {
public:
    ClampAccess(MetalSubmitQueue& queue, const CsBeginPass* open)
        : m_queue(queue), m_before(std::exchange(queue.m_clamp_access, std::nullopt)) {
        if (open == nullptr || !open->access || !queue.m_recorder || !queue.m_recorder->stage_ordering() ||
            diagnostics::ab_cycle_off("vertex-waits")) return;
        queue.m_clamp_access = queue.pass_access(*open, false);
    }
    ~ClampAccess() { m_queue.m_clamp_access = m_before; }
    ClampAccess(const ClampAccess&) = delete;
    ClampAccess& operator=(const ClampAccess&) = delete;

    /// The scan goes on into @p next, whose draws may read something else.
    /// @p computing: a kernel is encoded already.
    void carry(const CsBeginPass& next, bool computing) {
        if (!m_queue.m_clamp_access) return;
        const MetalPassAccess access = m_queue.pass_access(next, false);
        m_queue.m_clamp_access->join(access);
        if (computing) m_queue.m_recorder->add_vertex_access(access);
    }

private:
    MetalSubmitQueue& m_queue;
    std::optional<MetalPassAccess> m_before;
};

void MetalSubmitQueue::begin_clamp_compute() {
    if (m_clamp_access) m_recorder->begin_vertex_compute(*m_clamp_access);
    else m_recorder->begin_compute();
}

MetalSubmitQueue::ClampView MetalSubmitQueue::find_clamp_shadow(void* args, u64 limit, u32 multiple,
                                                              usize args_offset, usize stride,
                                                              u32 count, bool count_hit) {
    if (count == 1u) {
        for (const auto& entry : m_clamp_scattered) {
            if (entry.args != args || entry.limit != limit ||
                entry.multiple != multiple || entry.epoch != m_clamp_epoch) continue;
            const auto match = std::lower_bound(entry.offsets.begin(), entry.offsets.end(), args_offset);
            if (match == entry.offsets.end() || *match != args_offset) continue;
            if (count_hit && frame_profile::enabled()) {
                frame_profile::add(frame_profile::Counter::IndexClampCacheHits);
            }
            const usize ordinal = static_cast<usize>(match - entry.offsets.begin());
            return {entry.shadow.buffer, entry.shadow.offset + ordinal * kArgsRecordBytes, kArgsRecordBytes};
        }
    }
    // A pass's shadows are built ahead in draw order: start after the last
    // hit, wrapping, so a pass of n draws looks up in O(n), not O(n^2).
    const usize cached = m_clamp_cache.size();
    for (usize k = 0; k < cached; ++k) {
        const usize index = (m_clamp_cache_next + k) % cached;
        const ClampShadow& entry = m_clamp_cache[index];
        if (entry.args != args || entry.limit != limit ||
            entry.multiple != multiple || entry.epoch != m_clamp_epoch ||
            args_offset < entry.first) continue;
        const usize relative = args_offset - entry.first;
        if (relative % entry.stride != 0) continue;
        const usize ordinal = relative / entry.stride;
        if (ordinal >= entry.count) continue;
        usize shadow_stride = kArgsRecordBytes;
        if (count > 1u) {
            if (stride % entry.stride != 0) continue;
            const usize step = stride / entry.stride;
            if (count - 1u > (entry.count - ordinal - 1u) / step) continue;
            shadow_stride *= step;
        }
        if (count_hit && frame_profile::enabled()) {
            frame_profile::add(frame_profile::Counter::IndexClampCacheHits);
        }
        m_clamp_cache_next = ordinal + count >= entry.count ? index + 1 : index;
        return {entry.shadow.buffer, entry.shadow.offset + ordinal * kArgsRecordBytes, shadow_stride};
    }
    return {};
}

MetalSubmitQueue::ClampView MetalSubmitQueue::clamped_indexed_indirect_args(
    const CsDraw& draw, u64 pass_id, usize args_offset, usize stride,
    u32 count, bool allow_build, bool* preclamp_compute) {
    if (!m_recorder || !draw.indexed || draw.indirect_args == nullptr ||
        draw.index_buffer == nullptr || draw.tess_factors != nullptr ||
        count == 0 || stride == 0 || ((args_offset | stride) % sizeof(u32)) != 0) {
        return {};
    }
    id<MTLBuffer> args = (__bridge id<MTLBuffer>)draw.indirect_args;
    const usize args_length = args.length;
    if (args_offset > args_length || args_length - args_offset < kArgsRecordBytes ||
        count - 1u > (args_length - args_offset - kArgsRecordBytes) / stride) {
        return {};
    }
    if (draw.indirect_index_span_proven) return {draw.indirect_args, args_offset, stride};

    const u64 limit = clamp_index_limit(draw);
    const u32 multiple = indices_per_primitive(draw.primitive);
    const bool profile = frame_profile::enabled();
    clamp_follow_command_buffer();
    if (const ClampView hit = find_clamp_shadow(draw.indirect_args, limit, multiple, args_offset,
                                                stride, count, true);
        hit.buffer != nullptr) {
        return hit;
    }
    if (!allow_build) return {};
    if (profile && pass_id != 0) [[unlikely]] {
        // Why an in-pass draw found no shadow: one for its record went stale
        // (and what staled it), a command-buffer change dropped the cache, or
        // none was built ahead.
        const char* stale = nullptr;
        for (const ClampShadow& entry : m_clamp_cache) {
            if (entry.args == draw.indirect_args && entry.epoch != m_clamp_epoch &&
                args_offset >= entry.first &&
                args_offset < entry.first + static_cast<usize>(entry.count) * entry.stride) {
                stale = entry.epoch == 0 ? "clamp-miss:stale:draw-writes" : m_clamp_epoch_reason;
                break;
            }
        }
        const char* why = stale != nullptr ? stale
                          : m_clamp_cleared_by_cb ? "clamp-miss:cb-change"
                          : !m_encode_cursor_valid ? "clamp-miss:not-built:no-cursor"
                          : !m_preclamp_end_valid ? "clamp-miss:not-built:no-scan"
                          : m_encode_cursor >= m_preclamp_end ? "clamp-miss:not-built:past-scan"
                                                              : "clamp-miss:not-built:in-scan";
        frame_profile::note_internal(why);
        // DIAGNOSTIC (VITREO_D3D12_PROFILE): the first in-scan misses, with
        // every shadow cached for the same argument buffer, to show which
        // key field differs between the scan's build and this lookup.
        static std::atomic<int> dumped{0};
        if (std::strcmp(why, "clamp-miss:not-built:in-scan") == 0 &&
            dumped.fetch_add(1, std::memory_order_relaxed) < 12) {
            std::fprintf(stderr,
                         "[clamp-miss] args=%p off=%zu stride=%zu count=%u limit=%llu mult=%u "
                         "epoch=%llu idx=%p idxoff=%zu run=%d op=%d cache=%zu scattered=%zu\n",
                         draw.indirect_args, args_offset, stride, count,
                         static_cast<unsigned long long>(limit), multiple,
                         static_cast<unsigned long long>(m_clamp_epoch), draw.index_buffer,
                         static_cast<usize>(draw.index_offset), draw.indirect_stride != 0 ? 1 : 0,
                         m_encode_cursor_valid ? static_cast<int>(m_encode_cursor->kind) : -1,
                         m_clamp_cache.size(), m_clamp_scattered.size());
            int shown = 0;
            for (const ClampShadow& e : m_clamp_cache) {
                if (e.args != draw.indirect_args || shown >= 6) continue;
                ++shown;
                std::fprintf(stderr,
                             "[clamp-miss]   shadow first=%zu stride=%zu count=%u limit=%llu "
                             "mult=%u epoch=%llu\n",
                             e.first, e.stride, e.count, static_cast<unsigned long long>(e.limit),
                             e.multiple, static_cast<unsigned long long>(e.epoch));
            }
        }
        if (m_encode_cursor_valid && m_preclamp_end_valid && m_encode_cursor >= m_preclamp_end &&
            m_preclamp_end != m_encode_end) {
            frame_profile::note_internal(preclamp_stop_label(m_preclamp_end->kind));
        }
    }
    void* const pipeline = clamp_pipeline();
    if (pipeline == nullptr) return {};
    // pass_id 0 is a preclamp scan, before a render encoder opens.
    const bool in_pass = pass_id != 0;
    if (in_pass && (pass_id != m_open_pass || m_open_begin == nullptr)) return {};
    if (!in_pass && m_recorder->has_render_encoder()) return {};

    std::optional<CsBeginPass> resume;
    if (in_pass) {
        resume = *m_open_begin;
        retain_begin(*resume);
        // Ending an encoder may hit the submit cap and commit its native
        // command buffer. Pin scratch to the buffer that encodes the kernel.
        close_open_pass();
        // The encoder is closed for this draw's kernel anyway: build the
        // shadows of the rest of the list the reopened encoder will carry
        // too, so its later draws do not each close it again. A DrawRun
        // record resumes from itself: its own shadow and the rest of its run
        // (decoded from its own state, the base of the next record's delta)
        // come first. A full Draw's later repetitions are built below.
        if (m_encode_cursor_valid && m_encode_cursor != m_encode_end &&
            !diagnostics::ab_cycle_off("index-clamp-continue")) {
            const PreclampResume from_here{&draw, m_encode_run_active, m_encode_run_next,
                                           m_encode_run_end, m_encode_run_left};
            preclamp_pass(std::next(m_encode_cursor), m_encode_end, &*resume, &from_here);
            if (const ClampView built = find_clamp_shadow(draw.indirect_args, limit, multiple,
                                                          args_offset, stride, count, true);
                built.buffer != nullptr) {
                if (!reopen_pass(pass_id, &*resume)) {
                    release_begin(*resume);
                    std::fprintf(stderr,
                                 "[metal] index clamp: pass %llu could not be reopened\n",
                                 static_cast<unsigned long long>(pass_id));
                    return {};
                }
                release_begin(*resume);
                return built;
            }
        }
    }
    std::optional<ClampAccess> access;
    if (resume) access.emplace(*this, &*resume);
    const auto reopen = [&] {
        if (!resume) return true;
        const bool opened = reopen_pass(pass_id, &*resume);
        release_begin(*resume);
        return opened;
    };

    m_recorder->ensure_begun();
    clamp_follow_command_buffer();
    id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)m_recorder->command_buffer();
    if (cb == nil) {
        (void)reopen();
        return {};
    }
    m_clamp_command_buffer_serial = m_recorder->command_buffer_serial();
    const usize bytes = static_cast<usize>(count) * kArgsRecordBytes;
    usize shadow_offset = 0;
    id<MTLBuffer> shadow = nil;
    if (bytes <= kClampSlabBytes) {
        const auto slab = reserve_clamp_slab((__bridge void*)cb, bytes);
        shadow = (__bridge id<MTLBuffer>)slab.buffer;
        shadow_offset = slab.offset;
    } else {
        id<MTLBuffer> made = new_clamp_buffer(cb.device, bytes, m_clamp_access.has_value());
        if (ClampLease* lease = lease_clamp_buffer(
                made != nil ? (__bridge_retained void*)made : nullptr, false, cb)) {
            m_clamp_leases.push_back(lease);
            shadow = (__bridge id<MTLBuffer>)lease->buffer;
        }
    }
    if (shadow == nil) {
        (void)reopen();
        return {};
    }

    // Separate preclamp runs write disjoint shadow slices. They can use
    // one compute encoder, and all stores precede the render encoder.
    if (preclamp_compute == nullptr || !*preclamp_compute) begin_clamp_compute();
    if (!m_recorder->has_open_compute()) {
        (void)reopen();
        return {};
    }
    m_recorder->set_compute_pipeline(pipeline);
    m_recorder->set_compute_buffer(draw.indirect_args, 0, 0);
    m_recorder->set_compute_buffer((__bridge void*)shadow, 0, 1);
    const ClampParams params{args_offset / sizeof(u32), stride / sizeof(u32),
                             static_cast<u32>(shadow_offset / sizeof(u32)), count,
                             static_cast<u32>(std::min<u64>(limit, UINT32_MAX)), multiple};
    m_recorder->set_compute_bytes(&params, sizeof(params), 2);
    const u32 threads = 64;
    m_recorder->dispatch(static_cast<u32>((static_cast<u64>(count) + threads - 1u) / threads),
                         1, 1, threads, 1, 1);
    note_clamp_work(count, args_length);
    if (preclamp_compute != nullptr) *preclamp_compute = true;
    else m_recorder->end_compute();

    // Metal retains the bound scratch until this command buffer completes.
    // Never look up these borrowed handles from a different command buffer.
    if (!reopen()) {
        std::fprintf(stderr,
                     "[metal] index clamp: pass %llu could not be reopened\n",
                     static_cast<unsigned long long>(pass_id));
        return {};
    }
    const ClampView result{(__bridge void*)shadow, shadow_offset, kArgsRecordBytes};
    clamp_note_args(draw.indirect_args);
    m_clamp_cache.push_back({draw.indirect_args, result, args_offset, stride,
                             count, limit, multiple, m_clamp_epoch});
    return result;
}

bool MetalSubmitQueue::preclamp_scattered(const CsDraw& draw, std::vector<usize> offsets,
                                         bool& computing) {
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    if (offsets.size() < kMinimumScatteredRecords) return false;

    id<MTLBuffer> args = (__bridge id<MTLBuffer>)draw.indirect_args;
    const usize args_length = args.length;
    for (usize offset : offsets) {
        if (offset % sizeof(u32) != 0 || offset > args_length ||
            args_length - offset < kArgsRecordBytes) return false;
    }
    const u64 limit = clamp_index_limit(draw);
    const u32 multiple = indices_per_primitive(draw.primitive);
    clamp_follow_command_buffer();
    for (const auto& entry : m_clamp_scattered) {
        if (entry.args == draw.indirect_args && entry.limit == limit && entry.multiple == multiple &&
            entry.epoch == m_clamp_epoch &&
            std::includes(entry.offsets.begin(), entry.offsets.end(), offsets.begin(), offsets.end())) {
            return true;
        }
    }
    void* const pipeline = clamp_pipeline(ClampKernel::Scattered);
    if (pipeline == nullptr) return false;
    m_recorder->ensure_begun();
    id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)m_recorder->command_buffer();
    if (cb == nil) return false;
    m_clamp_command_buffer_serial = m_recorder->command_buffer_serial();

    static_assert(sizeof(usize) == sizeof(u64));
    id<MTLBuffer> worklist = [cb.device newBufferWithBytes:offsets.data()
        length:offsets.size() * sizeof(usize) options:MTLResourceStorageModeShared];
    if (worklist == nil) return false;
    const auto shadow = reserve_clamp_slab((__bridge void*)cb, offsets.size() * kArgsRecordBytes);
    if (shadow.buffer == nullptr) return false;
    if (!computing) begin_clamp_compute();
    if (!m_recorder->has_open_compute()) return false;
    computing = true;
    m_recorder->set_compute_pipeline(pipeline);
    m_recorder->set_compute_buffer(draw.indirect_args, 0, 0);
    m_recorder->set_compute_buffer(shadow.buffer, 0, 1);
    m_recorder->set_compute_buffer((__bridge void*)worklist, 0, 3);
    const u32 count = static_cast<u32>(offsets.size());
    const ClampParams params{0u, 0u, static_cast<u32>(shadow.offset / sizeof(u32)), count,
                             static_cast<u32>(std::min<u64>(limit, UINT32_MAX)), multiple};
    m_recorder->set_compute_bytes(&params, sizeof(params), 2);
    constexpr u32 threads = 64;
    m_recorder->dispatch((count + threads - 1u) / threads, 1, 1, threads, 1, 1);
    note_clamp_work(count, args_length);
    clamp_note_args(draw.indirect_args);
    m_clamp_scattered.push_back({draw.indirect_args, shadow, limit, multiple, m_clamp_epoch,
                                 std::move(offsets)});
    return true;
}

void MetalSubmitQueue::preclamp_listed(std::vector<ListedClamp>& records, bool& computing) {
    if (records.empty()) return;
    // One dispatch per argument buffer however many index limits its
    // records have (one per draw when each binds its index buffer at its
    // own offset, as UE's D3D12 mesh draws do).
    std::stable_sort(records.begin(), records.end(), [](const ListedClamp& a, const ListedClamp& b) {
        return std::less<void*>{}(a.args, b.args);
    });
    void* const pipeline = clamp_pipeline(ClampKernel::Listed);
    constexpr usize kMaximumListed = kClampSlabBytes / kArgsRecordBytes;
    // setBytes takes at most 4 KiB; a longer list goes in a buffer.
    constexpr usize kInlineListBytes = 4096;
    std::vector<ListedRecord> list;
    for (usize first = 0; first < records.size() && pipeline != nullptr;) {
        void* const args_handle = records[first].args;
        usize last = first;
        while (last < records.size() && records[last].args == args_handle && last - first < kMaximumListed) {
            ++last;
        }
        const usize n = last - first;
        id<MTLBuffer> args = (__bridge id<MTLBuffer>)args_handle;
        const usize args_length = args.length;
        m_recorder->ensure_begun();
        clamp_follow_command_buffer();
        id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)m_recorder->command_buffer();
        if (cb == nil) break;
        m_clamp_command_buffer_serial = m_recorder->command_buffer_serial();
        const auto shadow = reserve_clamp_slab((__bridge void*)cb, n * kArgsRecordBytes);
        if (shadow.buffer == nullptr) break;
        list.clear();
        for (usize k = first; k < last; ++k) {
            list.push_back({records[k].offset, static_cast<u32>(std::min<u64>(records[k].limit, UINT32_MAX)),
                            records[k].multiple});
        }
        const usize list_bytes = n * sizeof(ListedRecord);
        id<MTLBuffer> worklist = nil;
        if (list_bytes > kInlineListBytes) {
            worklist = [cb.device newBufferWithBytes:list.data() length:list_bytes
                                             options:MTLResourceStorageModeShared];
            if (worklist == nil) break;
        }
        if (!computing) begin_clamp_compute();
        if (!m_recorder->has_open_compute()) break;
        computing = true;
        m_recorder->set_compute_pipeline(pipeline);
        m_recorder->set_compute_buffer(args_handle, 0, 0);
        m_recorder->set_compute_buffer(shadow.buffer, 0, 1);
        const ClampParams params{0u, 0u, static_cast<u32>(shadow.offset / sizeof(u32)),
                                 static_cast<u32>(n), 0u, 1u};
        m_recorder->set_compute_bytes(&params, sizeof(params), 2);
        if (worklist != nil) {
            m_recorder->set_compute_buffer((__bridge void*)worklist, 0, 3);
        } else {
            m_recorder->set_compute_bytes(list.data(), list_bytes, 3);
        }
        constexpr u32 threads = 64;
        m_recorder->dispatch(static_cast<u32>((n + threads - 1u) / threads), 1, 1, threads, 1, 1);
        note_clamp_work(static_cast<u32>(n), args_length);
        clamp_note_args(args_handle);
        for (usize k = first; k < last; ++k) {
            const ClampView view{shadow.buffer, shadow.offset + (k - first) * kArgsRecordBytes,
                                 kArgsRecordBytes};
            m_clamp_cache.push_back({args_handle, view, records[k].offset, kArgsRecordBytes, 1u,
                                     records[k].limit, records[k].multiple, m_clamp_epoch});
        }
        first = last;
    }
    // Records not built here (no pipeline, no command buffer or scratch)
    // are built by their own draws in the pass.
    records.clear();
}

void MetalSubmitQueue::preclamp_pass(OpList::iterator from, OpList::iterator end,
                                     const CsBeginPass* open, const PreclampResume* resume) {
    if (!m_recorder || m_recorder->has_render_encoder()) return;
    // What the encoder about to open carries through without a boundary: a
    // marker, its EndPass, and a BeginPass that continues it
    // (encode_op_begin_pass). D3D11 and D3D12 frontends begin and end a pass
    // around every draw and rely on that continuation, so stopping at the
    // first EndPass built the first draw's shadow only; every later draw
    // then missed, closed the encoder for its own clamp kernel and reopened
    // it -- one render encoder (a full load and store) per draw.
    const bool merging = open != nullptr && pass_merge_enabled() && !gpu_watch_split() &&
                         !diagnostics::ab_cycle_off("index-clamp-continue");
    const auto carried = [&](const Op& op) {
        if (op.kind == OpKind::DebugMarker || op.kind == OpKind::EndPass) return true;
        return merging && op.kind == OpKind::BeginPass && op.begin &&
               descriptors_continue(*open, *op.begin);
    };
    const CsDraw* pending = nullptr;
    usize stride = kArgsRecordBytes;
    u32 count = 0;
    bool computing = false;
    ClampAccess access(*this, open);
    // Runs of one record, built together per argument buffer at the end.
    std::vector<ListedClamp> listed;
    const auto flush = [&] {
        if (pending == nullptr) return;
        const CsDraw& d = *pending;
        pending = nullptr;
        if (count != 1u) {
            (void)clamped_indexed_indirect_args(d, 0, d.indirect_offset, stride, count, true, &computing);
            return;
        }
        // As clamped_indexed_indirect_args checks a record before building it.
        id<MTLBuffer> args = (__bridge id<MTLBuffer>)d.indirect_args;
        const usize offset = d.indirect_offset;
        const usize args_length = args.length;
        if (d.index_buffer == nullptr || offset % sizeof(u32) != 0 || offset > args_length ||
            args_length - offset < kArgsRecordBytes) {
            return;
        }
        const u64 limit = clamp_index_limit(d);
        const u32 multiple = indices_per_primitive(d.primitive);
        clamp_follow_command_buffer();
        if (find_clamp_shadow(d.indirect_args, limit, multiple, offset, kArgsRecordBytes, 1u, false)
                .buffer != nullptr) {
            return;
        }
        listed.push_back({d.indirect_args, offset, limit, multiple});
    };
    // A decoded DrawRun draw lives in run_state, which the next record
    // overwrites: a pending one keeps the fields the clamp reads here.
    std::optional<CsDraw> run_state;
    bool run_valid = m_delta_valid;
    std::optional<CsDraw> pending_store;
    // Joins @p draw to the pending run or starts a new one.
    const auto consider = [&](const CsDraw& draw, bool owned) {
        if (!clamp_candidate(draw)) return;
        // A repetition reads the next record only after the one before it
        // may have rewritten it (encode_draw builds those one at a time).
        const bool rewrites_own = draw.indirect_stride != 0 && draw_rewrites_own_records(draw);
        const u32 records = (draw.indirect_stride != 0 && !rewrites_own) ? draw.repetitions : 1u;
        const usize step = draw.indirect_stride != 0 ? draw.indirect_stride : kArgsRecordBytes;
        if (pending != nullptr && pending->indirect_args == draw.indirect_args &&
            pending->index_buffer == draw.index_buffer &&
            pending->index_offset == draw.index_offset && pending->index_type == draw.index_type &&
            indices_per_primitive(pending->primitive) == indices_per_primitive(draw.primitive) &&
            draw.indirect_offset > pending->indirect_offset) {
            const usize distance = draw.indirect_offset - pending->indirect_offset;
            const usize candidate_step = count == 1u ? distance : stride;
            if (distance % candidate_step == 0 && distance / candidate_step == count &&
                (records == 1u || candidate_step == step) && records <= UINT32_MAX - count) {
                stride = candidate_step;
                count += records;
                return;
            }
        }
        flush();
        if (owned) {
            pending = &draw;
        } else {
            if (!pending_store) pending_store.emplace();
            CsDraw& kept = *pending_store;
            kept.indexed = draw.indexed;
            kept.indirect_args = draw.indirect_args;
            kept.indirect_offset = draw.indirect_offset;
            kept.indirect_index_span_proven = draw.indirect_index_span_proven;
            kept.index_buffer = draw.index_buffer;
            kept.index_offset = draw.index_offset;
            kept.index_type = draw.index_type;
            kept.primitive = draw.primitive;
            kept.tess_factors = draw.tess_factors;
            pending = &kept;
        }
        stride = step;
        count = records;
    };
    // What the draws scanned so far may write. A shadow is built from the
    // record as the GPU holds it when the scan's kernels run, before any of
    // those draws: a draw whose argument buffer an earlier one may write is
    // where the scan stops. A draw that writes other buffers -- UE's
    // D3D12 root signature binds a pixel u# table on nearly every draw --
    // does not.
    ScanWrites written;
    // False where the scan stops: before @p draw (an earlier draw may have
    // written its record) or after it (its later repetitions read records
    // it may write itself). Either way its op is not wholly covered.
    const auto visit = [&](const CsDraw& draw, bool owned) -> bool {
        const bool candidate = clamp_candidate(draw);
        if (candidate && written.may_have_written(draw)) return false;
        consider(draw, owned);
        written.note(draw);
        return !(candidate && draw_rewrites_own_records(draw));
    };
    const auto finish = [&](OpList::iterator stop) {
        m_preclamp_end = stop;
        m_preclamp_end_valid = true;
        flush();
        preclamp_listed(listed, computing);
        if (computing) m_recorder->end_compute();
    };

    if (resume != nullptr && resume->current != nullptr) {
        if (resume->in_run) {
            // A DrawRun record missed in the pass: it, then the rest of its
            // run decoded from its own state -- the base the next record's
            // delta, and the following DrawRun's, are recorded against.
            run_state.emplace(*resume->current);
            run_valid = true;
            bool covered = visit(*run_state, false);
            const u8* record = resume->next;
            for (u32 i = 0; covered && i < resume->left && record != nullptr && record < resume->end; ++i) {
                const auto* head = reinterpret_cast<const DeltaHead*>(record);
                if (head->bytes == 0) {
                    run_valid = false;
                    break;
                }
                if (apply_delta(record, *run_state, run_valid)) covered = visit(*run_state, false);
                record += head->bytes;
            }
            if (!covered) {
                finish(std::prev(from));  // the run being encoded is not wholly covered
                return;
            }
        } else if (resume->current->repetitions == 1u && resume->current->indirect_stride == 0) {
            // A full Draw of one record missed: it is built with the rest.
            (void)visit(*resume->current, false);
        } else {
            // A repeated Draw missed partway: encode_draw builds the records
            // it has left. It runs before everything scanned here.
            written.note(*resume->current);
        }
    }

    auto next_probe = from;
    std::vector<usize> offsets;
    auto stop = end;  // the first op this scan does not cover
    for (auto it = from; it != end;) {
        const Op& op = *it;
        if (it == next_probe) {
            next_probe = std::next(it);
            if (op.kind == OpKind::Draw && op.draw) {
                const CsDraw& first = *op.draw;
                auto after = it;
                offsets.clear();
                bool stops = false;
                bool irregular = false;
                usize scanned = 0;
                usize previous = 0;
                usize step = 0;
                ScanWrites probe = written;
                constexpr usize kMaximumScatteredRecords = kClampSlabBytes / kArgsRecordBytes;
                for (; after != end && scanned < kMaximumScatteredRecords; ++after) {
                    if (carried(*after)) continue;
                    if (after->kind != OpKind::Draw || !after->draw) break;
                    const CsDraw& d = *after->draw;
                    if (!d.indexed || d.indirect_args == nullptr || d.index_buffer == nullptr ||
                        d.tess_factors != nullptr || d.indirect_index_span_proven || d.indirect_stride != 0 ||
                        d.indirect_args != first.indirect_args || d.index_buffer != first.index_buffer ||
                        d.index_type != first.index_type || d.index_offset != first.index_offset ||
                        indices_per_primitive(d.primitive) != indices_per_primitive(first.primitive)) break;
                    // Its record may be rewritten before it reads it: by an
                    // earlier draw, or (a repetition) by itself.
                    if (probe.may_have_written(d) || draw_rewrites_own_records(d)) {
                        stops = true;
                        break;
                    }
                    const usize offset = d.indirect_offset;
                    if (!irregular && scanned != 0) {
                        if (offset >= previous && scanned == 1) {
                            step = offset - previous;
                        } else if (offset < previous || offset - previous != step) {
                            irregular = true;
                            // The prefix was affine. Expand it only after a
                            // mismatch so a regular run allocates no worklist.
                            for (usize i = 0; i < scanned; ++i) {
                                offsets.push_back(first.indirect_offset + i * step);
                            }
                        }
                    }
                    if (irregular) offsets.push_back(offset);
                    previous = offset;
                    ++scanned;
                    probe.note(d);
                }
                if (scanned != 0) next_probe = after;
                if (offsets.size() >= kMinimumScatteredRecords) {
                    flush();
                    if (preclamp_scattered(first, std::move(offsets), computing)) {
                        // Full draws: the DrawRun after them starts from a
                        // keyframe (encode_op).
                        written = std::move(probe);
                        run_valid = false;
                        for (auto passed = it; passed != after; ++passed) {
                            if (passed->kind == OpKind::BeginPass) access.carry(*passed->begin, computing);
                        }
                        if (stops) {
                            stop = after;
                            break;
                        }
                        it = after;
                        continue;
                    }
                }
            }
        }
        ++it;
        stop = it;
        if (carried(op)) {
            if (op.kind == OpKind::BeginPass) access.carry(*op.begin, computing);
            continue;
        }
        if (op.kind == OpKind::Draw && op.draw) {
            // encode: a full draw is state the DrawRuns after it do not know.
            run_valid = false;
            if (!visit(*op.draw, true)) {
                stop = std::prev(it);
                break;
            }
            continue;
        }
        if (op.kind == OpKind::DrawRun && merging) {
            // Delta-recorded draws, decoded against the encoder's delta state
            // as encode_op_draw_run will decode them, into a copy of it.
            if (!run_state) run_state.emplace(m_delta_state);
            bool covered = true;
            const u8* record = op.run;
            const u8* const run_end = op.run + op.run_bytes;
            for (u32 i = 0; i < op.run_draws && record < run_end; ++i) {
                const auto* head = reinterpret_cast<const DeltaHead*>(record);
                if (head->bytes == 0) {
                    run_valid = false;
                    break;
                }
                if (apply_delta(record, *run_state, run_valid) && !visit(*run_state, false)) {
                    // Stopped inside the run: none of it counts as covered.
                    covered = false;
                    break;
                }
                record += head->bytes;
            }
            if (!covered) {
                stop = std::prev(it);
                break;
            }
            continue;
        }
        stop = std::prev(it);  // this op is not covered
        break;
    }
    finish(stop);
}

bool MetalSubmitQueue::segment_wants_preclamp(OpList::iterator from, OpList::iterator end,
                                              const CsBeginPass& open) const {
    // As preclamp_pass scans: up to a draw whose record an earlier draw of
    // the segment may write.
    ScanWrites written;
    for (auto it = from; it != end; ++it) {
        const Op& op = *it;
        if (op.kind == OpKind::DebugMarker || op.kind == OpKind::EndPass) continue;
        if (op.kind == OpKind::BeginPass) {
            if (op.begin && descriptors_continue(open, *op.begin)) continue;
            return false;
        }
        if (op.kind == OpKind::Draw && op.draw) {
            const CsDraw& d = *op.draw;
            if (clamp_candidate(d) && d.index_buffer != nullptr) {
                return !written.may_have_written(d);
            }
            written.note(d);
            continue;
        }
        if (op.kind == OpKind::DrawRun) {
            // A delta record's parameters lead it: an indirect draw names its
            // argument buffer there.
            const u8* record = op.run;
            const u8* const run_end = op.run + op.run_bytes;
            for (u32 i = 0; i < op.run_draws && record + sizeof(DeltaHead) + sizeof(DeltaParams) <= run_end; ++i) {
                const auto* head = reinterpret_cast<const DeltaHead*>(record);
                const auto* params = reinterpret_cast<const DeltaParams*>(record + sizeof(DeltaHead));
                if (params->indirect_args != nullptr && params->tess_factors == nullptr) {
                    return !written.may_have_written(params->indirect_args, params->indirect_offset,
                                                     params->indirect_offset + kArgsRecordBytes);
                }
                if (head->bytes == 0) break;
                record += head->bytes;
            }
            continue;
        }
        return false;
    }
    return false;
}

}  // namespace vitreo::graphics
