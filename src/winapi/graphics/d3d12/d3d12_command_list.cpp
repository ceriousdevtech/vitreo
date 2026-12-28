// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_command_list.cpp
/// @brief ID3D12CommandAllocator and ID3D12GraphicsCommandList recording.
///
/// A command list records a frontend command stream (Recording); nothing
/// reaches the backend until ExecuteCommandLists replays it
/// (d3d12_replay.cpp). That is what lets descriptor tables be resolved at
/// execution, as D3D12 requires: an application may rewrite a descriptor after
/// recording the draw that reads it and before executing the list. The CPU
/// descriptors a method takes BY HANDLE -- render targets, depth-stencil,
/// clears -- are read when the method is called, as Learn says they are ("the
/// descriptor ... can be reused immediately").
///
/// Recording methods return void. One that cannot be honoured records the
/// error Close then returns (Learn, Close: E_INVALIDARG for an invalid
/// argument, E_FAIL for an invalid call), and such a list can never be reset
/// or executed.

#include "winapi/graphics/common/dxgi_format_traits.hpp"
#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <cstring>

namespace vitreo::winapi::inline d3d12 {

/// Tile indexes GetResourceTiling reports (d3d12_queue.cpp). CopyTiles uses
/// the same space as UpdateTileMappings, standard mips then each slice's
/// packed tail.
[[nodiscard]] bool guest_tile_region(const Resource& resource, u32 x, u32 y, u32 z,
                                     u32 subresource, u32 num_tiles, bool use_box,
                                     u32 width, u32 height, u32 depth, bool strict,
                                     std::vector<u32>& out);
[[nodiscard]] bool guest_copy_tile(const Resource& resource, u32 index, u32& level,
                                   u32& slice, u32& texel_x, u32& texel_y,
                                   u32& tile_width, u32& tile_height);

namespace {

[[nodiscard]] bool list_type_supported(u32 type) {
    return type == D3D12_COMMAND_LIST_TYPE_DIRECT ||
           type == D3D12_COMMAND_LIST_TYPE_BUNDLE ||
           type == D3D12_COMMAND_LIST_TYPE_COMPUTE ||
           type == D3D12_COMMAND_LIST_TYPE_COPY;
}

/// Every D3D12_RESOURCE_STATES bit d3d12.h defines.
constexpr u32 kDefinedStates =
    0x3FFFu | D3D12_RESOURCE_STATE_VIDEO_DECODE_READ |
    D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE |
    D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ |
    D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE |
    D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ |
    D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE |
    D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE |
    D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE;
constexpr u32 kWriteStateBits =
    D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
    D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_STREAM_OUT |
    D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST |
    D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE |
    D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE |
    D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE;

/// The runtime's checks of a transition barrier (Learn, "Using resource
/// barriers"; measured, a04 close_rules): nullptr when valid.
const char* transition_violation(const Resource& r, u32 subresource, u32 before,
                                 u32 after, u32 list_type) {
    if (subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES &&
        subresource >= r.subresource_count()) {
        return "subresource out of range";
    }
    if (before == after) return "a transition to the same state";
    for (const u32 state : {before, after}) {
        if ((state & ~kDefinedStates) != 0) return "undefined state bits";
        const u32 writes = state & kWriteStateBits;
        // A write state stands alone: with no read state and no other write
        // state (read states combine; measured, a04 "COPY_DEST|
        // UNORDERED_ACCESS (write|write)": E_INVALIDARG at Close).
        if (writes != 0 && (writes != state || (writes & (writes - 1)) != 0)) {
            return "a write state combined";
        }
    }
    // Upload and readback resources keep their one state.
    if (r.heap_properties.type == D3D12_HEAP_TYPE_UPLOAD &&
        (after & ~D3D12_RESOURCE_STATE_GENERIC_READ) != 0) {
        return "an UPLOAD resource leaving GENERIC_READ";
    }
    if (r.heap_properties.type == D3D12_HEAP_TYPE_READBACK &&
        (after & ~(D3D12_RESOURCE_STATE_COPY_DEST |
                   D3D12_RESOURCE_STATE_RESOLVE_DEST)) != 0) {
        return "a READBACK resource leaving COPY_DEST";
    }
    // A state needs its usage flag.
    const u32 flags = r.desc.flags;
    if ((after & D3D12_RESOURCE_STATE_RENDER_TARGET) != 0 &&
        (r.is_buffer() || (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0)) {
        return "RENDER_TARGET without ALLOW_RENDER_TARGET";
    }
    if ((after & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0 &&
        (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
        return "UNORDERED_ACCESS without ALLOW_UNORDERED_ACCESS";
    }
    if ((after & (D3D12_RESOURCE_STATE_DEPTH_WRITE |
                  D3D12_RESOURCE_STATE_DEPTH_READ)) != 0 &&
        (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) {
        return "a depth state without ALLOW_DEPTH_STENCIL";
    }
    // Learn (command list types): a copy list knows copy states only, a
    // compute list no graphics-only state.
    const u32 both = before | after;
    if (list_type == D3D12_COMMAND_LIST_TYPE_COPY &&
        (both & ~(D3D12_RESOURCE_STATE_COPY_DEST |
                  D3D12_RESOURCE_STATE_COPY_SOURCE)) != 0) {
        return "a non-copy state on a copy list";
    }
    if (list_type == D3D12_COMMAND_LIST_TYPE_COMPUTE &&
        // (VERTEX_AND_CONSTANT_BUFFER is a compute state: constant buffers.)
        (both & (D3D12_RESOURCE_STATE_INDEX_BUFFER |
                 D3D12_RESOURCE_STATE_RENDER_TARGET |
                 D3D12_RESOURCE_STATE_DEPTH_WRITE |
                 D3D12_RESOURCE_STATE_DEPTH_READ |
                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                 D3D12_RESOURCE_STATE_STREAM_OUT |
                 D3D12_RESOURCE_STATE_RESOLVE_DEST |
                 D3D12_RESOURCE_STATE_RESOLVE_SOURCE)) != 0) {
        return "a graphics state on a compute list";
    }
    return nullptr;
}

/// Learn (D3D12_QUERY_HEAP_TYPE / D3D12_QUERY_TYPE): the query types each
/// heap type holds.
[[nodiscard]] bool query_type_fits(u32 heap_type, u32 type) {
    switch (heap_type) {
    case D3D12_QUERY_HEAP_TYPE_OCCLUSION:
        return type == D3D12_QUERY_TYPE_OCCLUSION ||
               type == D3D12_QUERY_TYPE_BINARY_OCCLUSION;
    case D3D12_QUERY_HEAP_TYPE_TIMESTAMP:
    case D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP:
        return type == D3D12_QUERY_TYPE_TIMESTAMP;
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:
        return type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1:
        return type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1;
    case D3D12_QUERY_HEAP_TYPE_SO_STATISTICS:
        return type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 &&
               type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3;
    default:
        return false;
    }
}

/// Bytes ResolveQueryData writes per query (d3d12.h: UINT64 for
/// occlusion and timestamps, D3D12_QUERY_DATA_PIPELINE_STATISTICS 11 x
/// UINT64, D3D12_QUERY_DATA_PIPELINE_STATISTICS1 14 x UINT64,
/// D3D12_QUERY_DATA_SO_STATISTICS 2 x UINT64).
[[nodiscard]] u64 query_result_bytes(u32 type) {
    switch (type) {
    case D3D12_QUERY_TYPE_PIPELINE_STATISTICS: return 88;
    case D3D12_QUERY_TYPE_PIPELINE_STATISTICS1: return 112;
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3: return 16;
    default: return 8;
    }
}

// CopyTiles region walk. The coordinate and region structs are 16 bytes on
// x86 and x64 (d3d12.h), the same layout UpdateTileMappings reads. Indexes
// are the ones GetResourceTiling reports; packed ones are refused. A tile
// outside its subresource is refused.
struct TileCoordinate {
    u32 x{0};
    u32 y{0};
    u32 z{0};
    u32 subresource{0};
};

struct TileRegion {
    u32 num_tiles{0};
    bool use_box{false};
    u32 width{0};
    u32 height{0};
    u32 depth{0};
};

bool read_tile_coordinate(GuestMemory& memory, GuestAddr address,
                          TileCoordinate& out) {
    std::array<u32, 4> words{};
    for (usize i = 0; i < words.size(); ++i) {
        const auto value = memory.read_u32(address + i * 4u);
        if (value.is_err()) return false;
        words[i] = value.value();
    }
    out = {words[0], words[1], words[2], words[3]};
    return true;
}

bool read_tile_region(GuestMemory& memory, GuestAddr address, TileRegion& out) {
    const auto tiles = memory.read_u32(address);
    const auto box = memory.read_u32(address + 4);
    const auto width = memory.read_u32(address + 8);
    const auto extents = memory.read_u32(address + 12);
    if (tiles.is_err() || box.is_err() || width.is_err() || extents.is_err()) {
        return false;
    }
    out.num_tiles = tiles.value();
    out.use_box = box.value() != 0;
    out.width = width.value();
    out.height = extents.value() & 0xFFFFu;
    out.depth = extents.value() >> 16;
    return true;
}

/// The linear-layout box of one mapped tile (Learn, CopyTiles remarks).
/// False sets @p why to the UNIMPLEMENTED case.
bool describe_copy_tile(const Resource& resource, u32 index, u64 buffer_offset,
                        cmd::CopyTile& out, const char*& why) {
    const ReservedTiles& tiles = *resource.tiles;
    out = {};
    out.index = index;
    out.buffer_offset = buffer_offset;
    if (tiles.buffer) {
        const u64 begin = static_cast<u64>(index) * ::vitreo::graphics::BACKEND_TILE_BYTES;
        if (begin >= resource.desc.width) {
            why = "tile the backend cannot copy";
            return false;
        }
        out.tiled_offset = begin;
        out.bytes = std::min(::vitreo::graphics::BACKEND_TILE_BYTES, resource.desc.width - begin);
        return out.bytes != 0;
    }
    u32 level = 0;
    u32 slice = 0;
    u32 x = 0;
    u32 y = 0;
    u32 tile_w = 0;
    u32 tile_h = 0;
    // A standard mip's tile (the caller refused packed ones). A tile at the
    // edge of a mip smaller than the tile is its clipped linear box.
    if (!guest_copy_tile(resource, index, level, slice, x, y, tile_w, tile_h)) {
        why = "tile the backend cannot copy";
        return false;
    }
    if (resource.texture == nullptr) {
        why = "tile the backend cannot copy";
        return false;
    }
    const ::vitreo::graphics::BackendTexture2DDesc& desc = resource.texture->desc();
    const ::vitreo::graphics::FormatInfo format = ::vitreo::graphics::format_table(desc.pixel_format);
    const u32 samples = std::max(1u, desc.sample_count);
    if (level >= desc.mip_levels || level >= 31 ||
        slice >= std::max(1u, desc.array_size) ||
        (format.is_compressed && samples != 1)) {
        why = "tile the backend cannot copy";
        return false;
    }
    const u32 level_w = std::max(1u, desc.width >> level);
    const u32 level_h = std::max(1u, desc.height >> level);
    if (x >= level_w || y >= level_h || tile_w == 0 || tile_h == 0) {
        why = "tile the backend cannot copy";
        return false;
    }
    out.texture = true;
    out.level = level;
    out.slice = slice;
    out.x = x;
    out.y = y;
    out.width = std::min(tile_w, level_w - x);
    out.height = std::min(tile_h, level_h - y);
    if (format.is_compressed) {
        const u64 block = ::vitreo::graphics::compressed_block_bytes(desc.pixel_format);
        if (block == 0 || tile_w % 4u != 0 || tile_h % 4u != 0) {
            why = "tile the backend cannot copy";
            return false;
        }
        out.row_pitch = (static_cast<u64>(tile_w) / 4u) * block;
    } else {
        // A multisampled pixel is its samples in index order (Learn).
        const u64 pixel = static_cast<u64>(format.bytes_per_pixel) * samples;
        if (pixel == 0) {
            why = "tile the backend cannot copy";
            return false;
        }
        out.row_pitch = static_cast<u64>(tile_w) * pixel;
    }
    if (out.row_pitch == 0 || out.width == 0 || out.height == 0) {
        why = "tile the backend cannot copy";
        return false;
    }
    return true;
}

/// Which planes a depth-stencil view format actually stores. A depth-only
/// view (D32_FLOAT, D16_UNORM) has no stencil plane, so a stencil
/// NO_ACCESS beside it is not a separate bind.
struct DepthStencilPlanes {
    bool depth{true};
    bool stencil{false};
};

[[nodiscard]] DepthStencilPlanes depth_stencil_planes(u32 format) {
    if (dxgi_stencil_only_view(format)) return {false, true};
    const bool stencil = dxgi_packed_depth_stencil(format) &&
                         (dxgi_dsv_capable(format) || dxgi_format_is_typeless(format));
    return {true, stencil};
}

/// DirectX-Specs "Render Passes", the disallowed-API list. Calling one
/// inside BeginRenderPass removes the command list.
[[nodiscard]] bool forbidden_during_render_pass(usize slot) {
    using S = GraphicsCommandListSlot;
    switch (slot) {
    case S::ClearState:
    case S::Dispatch:
    case S::CopyBufferRegion:
    case S::CopyTextureRegion:
    case S::CopyResource:
    case S::CopyTiles:
    case S::ResolveSubresource:
    case S::OMSetRenderTargets:
    case S::ClearDepthStencilView:
    case S::ClearRenderTargetView:
    case S::ClearUnorderedAccessViewUint:
    case S::ClearUnorderedAccessViewFloat:
    case S::DiscardResource:
    case S::ResolveQueryData:
    case S::AtomicCopyBufferUINT:
    case S::AtomicCopyBufferUINT64:
    case S::ResolveSubresourceRegion:
    case S::SetProtectedResourceSession:
    case S::DispatchRays:
    case S::DispatchMesh:
    case S::DispatchGraph:
        return true;
    default:
        return false;
    }
}

}  // namespace

// =============================================================================
// ID3D12CommandAllocator
// =============================================================================

void Frontend::create_command_allocator(Marshaler& m, Device& device) {
    // CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE, REFIID, void **).
    const u32 type = m.arg32(1);
    const GuestAddr out = m.arg_ptr(3);
    if (out != 0) (void)write_pointer(out, 0);
    if (out == 0 && list_type_supported(type)) {
        // Measured (a04 allocator "ppv=NULL").
        m.set_return(E_UNEXPECTED);
        return;
    }
    if (out == 0 || !list_type_supported(type)) {
        // The VIDEO_* types name engines this backend does not expose.
        if (type >= D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE &&
            type <= D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE) {
            unimplemented("ID3D12Device::CreateCommandAllocator",
                          "video command list types");
        }
        m.set_return(E_INVALIDARG);
        return;
    }
    auto allocator = std::make_unique<CommandAllocator>();
    allocator->device = device.address;
    allocator->type = type;
    if (switches::d3d12::d3d12_recording_pool.enabled()) {
        allocator->recordings = std::make_shared<RecordingPool>();
    }
    m.set_return(return_new_object(std::move(allocator), m.arg_ptr(2), out));
}

// --- CommandStore (d3d12_internal.hpp) --------------------------------------

namespace {

struct IdleChunks {
    std::mutex mutex;
    std::vector<std::unique_ptr<CommandStore::Chunk>> free;
};

/// Never destroyed: recordings outlive static destruction on worker threads.
IdleChunks& idle_chunks() {
    static auto* chunks = new IdleChunks;
    return *chunks;
}

}  // namespace

std::unique_ptr<CommandStore::Chunk> CommandStore::take_chunk() {
    IdleChunks& idle = idle_chunks();
    {
        std::lock_guard lock(idle.mutex);
        if (!idle.free.empty()) {
            auto chunk = std::move(idle.free.back());
            idle.free.pop_back();
            return chunk;
        }
    }
    return std::make_unique_for_overwrite<Chunk>();
}

void CommandStore::clear() noexcept {
    if (m_chunks.empty()) return;
    for (usize index = 0; index < m_size; ++index) std::destroy_at(&(*this)[index]);
    m_size = 0;
    {
        IdleChunks& idle = idle_chunks();
        std::lock_guard lock(idle.mutex);
        while (!m_chunks.empty() && (idle.free.size() + 1) * sizeof(Chunk) <= kIdleBytes) {
            idle.free.push_back(std::move(m_chunks.back()));
            m_chunks.pop_back();
        }
    }
    m_chunks.clear();
}

usize CommandStore::idle_bytes() {
    IdleChunks& idle = idle_chunks();
    std::lock_guard lock(idle.mutex);
    return idle.free.size() * sizeof(Chunk);
}

// --- RecordingPool (d3d12_internal.hpp) -------------------------------------

namespace {

/// Drop a pooled recording's contents, keeping its arenas' capacity.
void clear_pooled_recording(Recording& rec) {
    rec.commands.clear();
    rec.root_constants.clear();
    rec.vertex_buffers.clear();
    rec.render_targets.clear();
    rec.barrier_textures.clear();
    rec.compute_binding_plans.clear();
    rec.pending_builds.clear();
    rec.translated.reset();
    rec.type = 0;
    rec.has_dispatch = false;
    rec.graphics_writes = false;
    rec.vertex_textures = false;
    rec.initial_pso = 0;
    rec.initial_pso_serial = 0;
    rec.counted_kb = 0;
    rec.dirty = false;
}

/// The shared_ptr deleter of a pooled Recording: give it back to the pool
/// (wherever the last reference went), or free it when the allocator is gone
/// or the pool is at its hard cap. The commands go at once: an app leaves
/// allocators idle for a long time after their last use.
struct ReturnToPool {
    std::shared_ptr<RecordingPool> pool;
    void operator()(Recording* rec) const noexcept {
        rec->commands.clear();
        {
            std::lock_guard lock(pool->mutex);
            if (!pool->closed && pool->free.size() < RecordingPool::kHardCap) {
                ::vitreo::graphics::frame_profile::adjust_live("recordings", -1);
                ::vitreo::graphics::frame_profile::adjust_live(
                    "recording-KB", -static_cast<i64>(rec->counted_kb));
                rec->counted_kb = 0;
                rec->pooled = true;
                rec->dirty = true;
                pool->free.push_back(rec);
                return;
            }
        }
        delete rec;
    }
};

}  // namespace

RecordingPool::~RecordingPool() {
    for (Recording* rec : free) delete rec;
}

std::shared_ptr<Recording> take_recording(const std::shared_ptr<RecordingPool>& pool) {
    if (!pool) return std::make_shared<Recording>();
    Recording* rec = nullptr;
    {
        std::lock_guard lock(pool->mutex);
        ++pool->taken_since_reset;
        if (!pool->free.empty()) {
            rec = pool->free.back();
            pool->free.pop_back();
        }
    }
    if (rec == nullptr) {
        rec = new Recording();
    } else {
        if (rec->dirty) clear_pooled_recording(*rec);
        rec->pooled = false;
        ::vitreo::graphics::frame_profile::adjust_live("recordings", 1);
    }
    return std::shared_ptr<Recording>(rec, ReturnToPool{pool});
}

void reset_recording_pool(RecordingPool& pool) {
    std::vector<Recording*> held;
    {
        std::lock_guard lock(pool.mutex);
        // A decaying maximum of the recordings one Reset period needs.
        pool.high_water = std::max(pool.taken_since_reset,
                                   static_cast<u32>(u64{pool.high_water} * 7 / 8));
        pool.taken_since_reset = 0;
        held.swap(pool.free);
    }
    const usize keep =
        std::max<usize>(static_cast<usize>(pool.high_water) * RecordingPool::kTrimFactor, 2);
    std::vector<Recording*> excess;
    if (held.size() > keep) {
        excess.assign(held.begin() + static_cast<std::ptrdiff_t>(keep), held.end());
        held.resize(keep);
    }
    for (Recording* rec : held) {
        if (rec->dirty) clear_pooled_recording(*rec);
    }
    for (Recording* rec : excess) delete rec;
    std::vector<Recording*> late;
    {
        std::lock_guard lock(pool.mutex);
        // Returns that landed meanwhile stay (dirty); ours go in front.
        late.swap(pool.free);
        pool.free = std::move(held);
        pool.free.insert(pool.free.end(), late.begin(), late.end());
        late.clear();
        while (pool.free.size() > RecordingPool::kHardCap) {
            late.push_back(pool.free.back());
            pool.free.pop_back();
        }
    }
    for (Recording* rec : late) delete rec;
}

void close_recording_pool(RecordingPool& pool) {
    std::vector<Recording*> held;
    {
        std::lock_guard lock(pool.mutex);
        pool.closed = true;
        held.swap(pool.free);
    }
    for (Recording* rec : held) delete rec;
}

void Frontend::command_allocator_method(Marshaler& m,
                                        CommandAllocator& allocator,
                                        usize slot) {
    switch (slot) {
    case CommandAllocatorSlot::Reset:
        // Learn: "This method returns E_FAIL if there is an actively
        // recording command list referencing the command allocator."
        if (allocator.recording_lists != 0) {
            m.set_return(E_FAIL);
            return;
        }
        // Recorded commands belong to each list's Recording, which an
        // execution in flight holds itself. Those whose last reference is
        // gone are in the allocator's pool: drop their contents (keeping
        // capacity) and trim the pool, here on the recording thread.
        if (allocator.recordings) reset_recording_pool(*allocator.recordings);
        m.set_return(S_OK);
        return;
    default:
        unimplemented("ID3D12CommandAllocator", "slot");
        m.set_return(E_NOTIMPL);
        return;
    }
}

// =============================================================================
// Creation
// =============================================================================

void Frontend::create_command_list(Marshaler& m, Device& device, bool list1) {
    // CreateCommandList(UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
    //     ID3D12CommandAllocator *pCommandAllocator,
    //     ID3D12PipelineState *pInitialState, REFIID riid,
    //     void **ppCommandList).
    // ID3D12Device4::CreateCommandList1(UINT nodeMask, type,
    //     D3D12_COMMAND_LIST_FLAGS flags, REFIID riid, void **): created
    //     CLOSED, with no allocator.
    const u32 node_mask = m.arg32(1);
    const u32 type = m.arg32(2);
    const usize riid_index = list1 ? 4 : 5;
    const GuestAddr out = m.arg_ptr(riid_index + 1);
    if (out != 0) (void)write_pointer(out, 0);
    if (!list_type_supported(type) || node_mask > 1) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (out == 0) {
        // Measured (a04 list_create "ppv=NULL").
        m.set_return(E_UNEXPECTED);
        return;
    }
    auto list = std::make_unique<CommandList>();
    list->device = device.address;
    list->type = type;
    list->node_mask = node_mask;
    list->recording = std::make_shared<Recording>();
    list->recording->type = type;
    CommandAllocator* allocator = nullptr;
    if (list1) {
        // D3D12_COMMAND_LIST_FLAGS has no flag defined; measured (a04
        // list_create "CreateCommandList1(flags=1)"): S_OK all the same.
        list->closed = true;
    } else {
        allocator = find<CommandAllocator>(m.arg_ptr(3), Kind::CommandAllocator);
        // Learn: the allocator's type must match the list's, and an allocator
        // backs one recording list at a time.
        if (allocator == nullptr || allocator->type != type ||
            allocator->recording_lists != 0) {
            m.set_return(E_INVALIDARG);
            return;
        }
        if (allocator->recordings) {
            list->recording = take_recording(allocator->recordings);
            list->recording->type = type;
        }
        const GuestAddr initial = m.arg_ptr(4);
        if (initial != 0) {
            PipelineState* pso = find<PipelineState>(initial,
                                                     Kind::PipelineState);
            if (pso == nullptr) {
                m.set_return(E_INVALIDARG);
                return;
            }
            list->recording->initial_pso = pso->address;
            list->recording->initial_pso_serial = pso->serial;
            note_pipeline_use(*list->recording, *pso);
        }
        list->allocator = allocator->address;
    }
    const u32 result = return_new_object(std::move(list),
                                         m.arg_ptr(riid_index), out);
    // Learn: a list is created recording (CreateCommandList1: closed).
    if (result == S_OK && allocator != nullptr) ++allocator->recording_lists;
    m.set_return(result);
}

void Frontend::record_error(CommandList& list, u32 error, const char* method,
                            const char* why) {
    if (list.record_error == 0) {
        list.record_error = error;
        d3d12_diag("ID3D12GraphicsCommandList::%s: %s; list 0x%llx will fail "
                   "Close with 0x%08x",
                   method, why, static_cast<unsigned long long>(list.address),
                   error);
    }
}

bool Frontend::snapshot_cpu_descriptor(GuestAddr handle, DescriptorType type,
                                       Descriptor& out) {
    DescriptorHeap* heap = nullptr;
    const Descriptor* record = cpu_descriptor(handle, &heap);
    if (record == nullptr) return false;
    if ((type == DescriptorType::Rtv &&
         heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV) ||
        (type == DescriptorType::Dsv &&
         heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) ||
        (type == DescriptorType::Uav &&
         heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) {
        return false;
    }
    out = *record;
    return true;
}

// =============================================================================
// ID3D12GraphicsCommandList
// =============================================================================

/// The state every recording method of command_list_method shares: the
/// list, its recording, the method's name and slot, and the list type.
struct CommandListRecordState {
    Frontend& fe;
    Marshaler& m;
    CommandList& list;
    Recording& rec;
    usize slot;
    const char* name;
    bool bundle;
    bool compute;
    bool copy;
    usize pointer_size;

    // Learn (Command list types): copy lists take copies, barriers and
    // timestamps; compute lists no rasterizer or output-merger work.
    bool require(bool allowed) {
        if (!allowed) fe.record_error(list, E_FAIL, name,
                                      "not callable on this command list type");
        return allowed;
    }
    Resource* resource_ref(GuestAddr address, u64& serial) {
        Resource* resource = fe.find<Resource>(address, Kind::Resource);
        serial = resource != nullptr ? resource->serial : 0;
        return resource;
    }
};

void Frontend::prepare_closed_compute_bindings(Recording& rec) {
    cmd::SetPipelineState pipeline{rec.initial_pso, rec.initial_pso_serial};
    cmd::SetRootSignature root{true, 0, 0};
    std::map<std::pair<u64, u64>, u32> plans;
    u32 active = ~0u;
    bool checked = false;
    for (usize index = 0; index < rec.commands.size(); ++index) {
        Command& command = rec.commands[index];
        if (auto* dispatch = std::get_if<cmd::Dispatch>(&command)) {
            if (!checked) {
                checked = true;
                if (pipeline.pso != 0 && root.root != 0) {
                    auto [it, inserted] = plans.try_emplace(
                        std::pair{pipeline.serial, root.serial}, ~0u);
                    if (inserted) {
                        const auto* pso = find_serial<PipelineState>(
                            pipeline.pso, pipeline.serial, Kind::PipelineState);
                        const auto* signature = find_serial<RootSignature>(
                            root.root, root.serial, Kind::RootSignature);
                        if (pso != nullptr && pso->compute && pso->cs->present &&
                            signature != nullptr && signature->layout != nullptr) {
                            if (auto plan = make_closed_compute_binding_plan(*pso, *signature)) {
                                it->second = static_cast<u32>(rec.compute_binding_plans.size());
                                rec.compute_binding_plans.push_back(std::move(*plan));
                            }
                        }
                    }
                    active = it->second;
                }
            }
            dispatch->binding_plan = active;
            continue;
        }
        if (const auto* set = std::get_if<cmd::SetPipelineState>(&command)) {
            pipeline = *set;
        } else if (const auto* set = std::get_if<cmd::SetRootSignature>(&command)) {
            if (!set->compute) continue;
            root = *set;
        } else if (const auto* clear = std::get_if<cmd::ClearState>(&command)) {
            pipeline = {clear->pso, clear->serial};
            root = {true, 0, 0};
        } else if (std::holds_alternative<cmd::ExecuteBundle>(command)) {
            // A bundle can change both inherited states.
            pipeline = {};
            root = {true, 0, 0};
        } else {
            continue;
        }
        active = ~0u;
        checked = false;
    }
}

void Frontend::command_list_close(Marshaler& m, CommandList& list, const char* name) {
    // Learn: "E_FAIL if the command list has already been closed, or an
    // invalid API was called during command list recording"; an error
    // recorded earlier is what Close returns.
    if (list.closed) {
        m.set_return(E_FAIL);
        return;
    }
    if (list.in_render_pass) {
        record_error(list, E_FAIL, name, "closed inside a render pass");
    }
    // Measured (a04 close_rules "BeginQuery without EndQuery").
    if (!list.open_queries.empty()) {
        record_error(list, E_FAIL, name, "a query begun and never ended");
    }
    list.closed = true;
    if (list.record_error == 0 && list.recording && list.recording->has_dispatch &&
        (list.type == D3D12_COMMAND_LIST_TYPE_DIRECT || list.type == D3D12_COMMAND_LIST_TYPE_COMPUTE) &&
        switches::d3d12::d3d12_closed_compute_bindings.enabled()) {
        prepare_closed_compute_bindings(*list.recording);
    }
    if (list.record_error == 0 && list.recording &&
        (list.type == D3D12_COMMAND_LIST_TYPE_DIRECT || list.type == D3D12_COMMAND_LIST_TYPE_COMPUTE) &&
        close_translating()) {
        close_translate(list.recording);
    }
    if (::vitreo::graphics::frame_profile::enabled() && list.recording) {
        Recording& rec = *list.recording;
        u64 bytes = rec.commands.capacity_bytes() +
                    rec.compute_binding_plans.capacity() * sizeof(ClosedComputeBindingPlan) +
                    rec.root_constants.capacity_bytes() +
                    rec.vertex_buffers.capacity_bytes() +
                    rec.render_targets.capacity_bytes() +
                    rec.barrier_textures.capacity_bytes();
        for (const auto& plan : rec.compute_binding_plans) {
            bytes += plan.parameters.capacity() * sizeof(ClosedComputeBindingPlan::Parameter);
            bytes += plan.heap_window_segments.capacity() * sizeof(usize);
            for (const auto& parameter : plan.parameters) {
                bytes += parameter.ranges.capacity() * sizeof(ClosedComputeBindingPlan::TableRange);
            }
        }
        const u64 kb = bytes / 1024u;
        ::vitreo::graphics::frame_profile::adjust_live(
            "recording-KB", static_cast<i64>(kb) - static_cast<i64>(rec.counted_kb));
        rec.counted_kb = kb;
    }
    if (auto* allocator =
            find<CommandAllocator>(list.allocator, Kind::CommandAllocator);
        allocator != nullptr) {
        // Under the shared lock: another list's Reset may claim the
        // allocator as soon as this releases it.
        u32 claimed = allocator->recording_lists.load();
        while (claimed > 0 &&
               !allocator->recording_lists.compare_exchange_weak(claimed,
                                                                 claimed - 1)) {
        }
    }
    m.set_return(list.record_error != 0 ? list.record_error : S_OK);
    return;
}

void Frontend::command_list_reset(Marshaler& m, CommandList& list) {
    // Reset(ID3D12CommandAllocator *, ID3D12PipelineState *).
    // Learn: "If a call to Close fails, the command list can never be
    // reset. Calling Reset will result in the same error being returned
    // that Close returned." / the list must be closed.
    if (list.record_error != 0) {
        m.set_return(list.record_error);
        return;
    }
    if (!list.closed) {
        m.set_return(E_FAIL);
        return;
    }
    auto* allocator =
        find<CommandAllocator>(m.arg_ptr(1), Kind::CommandAllocator);
    // Learn: "E_INVALIDARG if the allocator is currently being used with
    // another command list in the 'recording' state."
    if (allocator == nullptr || allocator->type != list.type ||
        allocator->recording_lists != 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    GuestAddr initial = m.arg_ptr(2);
    u64 initial_serial = 0;
    PipelineState* initial_state = nullptr;
    if (initial != 0) {
        PipelineState* pso = find<PipelineState>(initial,
                                                 Kind::PipelineState);
        if (pso == nullptr) {
            m.set_return(E_INVALIDARG);
            return;
        }
        initial_state = pso;
        initial_serial = pso->serial;
    }
    // Claim the allocator (under the shared lock another list's Reset
    // may race for it: one wins, the other is E_INVALIDARG as above).
    u32 unclaimed = 0;
    if (!allocator->recording_lists.compare_exchange_strong(unclaimed, 1)) {
        m.set_return(E_INVALIDARG);
        return;
    }
    // A fresh recording: an execution still waiting holds the old one.
    list.recording = take_recording(allocator->recordings);
    list.recording->type = list.type;
    list.recording->initial_pso = initial;
    list.recording->initial_pso_serial = initial_serial;
    if (initial_state != nullptr) note_pipeline_use(*list.recording, *initial_state);
    list.allocator = allocator->address;
    list.closed = false;
    list.in_render_pass = false;
    list.render_pass_suspending = false;
    list.render_pass_allow_uav = false;
    list.render_pass_surfaces.clear();
    list.render_pass_suspend_open = false;
    list.render_pass_suspend_uav = false;
    list.render_pass_suspend_surfaces.clear();
    list.render_pass_resolves.clear();
    list.open_queries.clear();
    list.heaps = {};
    list.heaps_set = false;
    m.set_return(S_OK);
    return;
}

void Frontend::record_clear_state(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    // ClearState(ID3D12PipelineState *pPipelineState). Direct lists only.
    if (!st.require(!bundle && !copy && !compute)) return;
    const GuestAddr pso_address = m.arg_ptr(1);
    u64 serial = 0;
    if (pso_address != 0) {
        PipelineState* pso =
            find<PipelineState>(pso_address, Kind::PipelineState);
        if (pso == nullptr) {
            record_error(list, E_INVALIDARG, name, "not a pipeline state");
            return;
        }
        serial = pso->serial;
        note_pipeline_use(rec, *pso);
    }
    rec.commands.emplace_back(cmd::ClearState{pso_address, serial});
    return;
}

void Frontend::record_copy_buffer_region(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    // CopyBufferRegion(pDstBuffer, UINT64 DstOffset, pSrcBuffer,
    //     UINT64 SrcOffset, UINT64 NumBytes).
    if (!st.require(!bundle)) return;
    usize next = 0;
    const GuestAddr dst = m.arg_ptr(1);
    const u64 dst_offset = read_arg_u64(m, m_is_64bit, 2, next);
    const GuestAddr src = m.arg_ptr(next);
    const u64 src_offset = read_arg_u64(m, m_is_64bit, next + 1, next);
    const u64 bytes = read_arg_u64(m, m_is_64bit, next, next);
    u64 dst_serial = 0;
    u64 src_serial = 0;
    Resource* d = st.resource_ref(dst, dst_serial);
    Resource* s = st.resource_ref(src, src_serial);
    if (d == nullptr || s == nullptr || !d->is_buffer() ||
        !s->is_buffer() || dst_offset > d->desc.width ||
        bytes > d->desc.width - dst_offset ||
        src_offset > s->desc.width || bytes > s->desc.width - src_offset) {
        record_error(list, E_INVALIDARG, name, "invalid buffer region");
        return;
    }
    rec.commands.emplace_back(cmd::CopyBufferRegion{
        dst, dst_serial, dst_offset, src, src_serial, src_offset, bytes});
    return;
}

void Frontend::record_copy_texture_region(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    // CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION *pDst, DstX,
    //     DstY, DstZ, const D3D12_TEXTURE_COPY_LOCATION *pSrc,
    //     const D3D12_BOX *pSrcBox).
    if (!st.require(!bundle)) return;
    const auto read_location = [&](GuestAddr at, CopyLocation& out) {
        const auto& l = layout::D3D12_TEXTURE_COPY_LOCATION[m_is_64bit];
        GuestAddr resource = 0;
        if (at == 0 || !read_pointer(at + l.pResource, resource)) {
            return false;
        }
        u64 serial = 0;
        const Resource* r = st.resource_ref(resource, serial);
        // DirectX-Specs "Sampler Feedback": "Copying feedback maps
        // using CopyTextureRegion is not supported."
        if (r == nullptr || r->feedback_map) return false;
        out.resource = resource;
        out.serial = serial;
        out.type = read_u32(at + l.Type);
        if (out.type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
            out.subresource = read_u32(at + l.SubresourceIndex);
        } else if (out.type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
            out.offset = read_u64(at + l.PlacedFootprint_Offset);
            out.format = read_u32(at + l.PlacedFootprint_Footprint_Format);
            out.width = read_u32(at + l.PlacedFootprint_Footprint_Width);
            out.height = read_u32(at + l.PlacedFootprint_Footprint_Height);
            out.depth = read_u32(at + l.PlacedFootprint_Footprint_Depth);
            out.row_pitch =
                read_u32(at + l.PlacedFootprint_Footprint_RowPitch);
        } else {
            return false;
        }
        return true;
    };
    cmd::CopyTextureRegion copy_cmd{};
    if (!read_location(m.arg_ptr(1), copy_cmd.dst) ||
        !read_location(m.arg_ptr(5), copy_cmd.src)) {
        record_error(list, E_INVALIDARG, name, "invalid copy location");
        return;
    }
    copy_cmd.x = m.arg32(2);
    copy_cmd.y = m.arg32(3);
    copy_cmd.z = m.arg32(4);
    const GuestAddr box = m.arg_ptr(6);
    copy_cmd.has_box = box != 0;
    if (box != 0) {
        for (u32 index = 0; index < 6; ++index) {
            copy_cmd.box[index] = read_u32(box + index * 4);
        }
    }
    rec.commands.emplace_back(std::move(copy_cmd));
    return;
}

void Frontend::record_copy_resource(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    if (!st.require(!bundle)) return;
    u64 dst_serial = 0;
    u64 src_serial = 0;
    Resource* d = st.resource_ref(m.arg_ptr(1), dst_serial);
    Resource* s = st.resource_ref(m.arg_ptr(2), src_serial);
    // Learn (CopyResource): same dimension, size and sample count.
    if (d == nullptr || s == nullptr || d == s ||
        d->desc.dimension != s->desc.dimension ||
        d->desc.width != s->desc.width ||
        d->desc.height != s->desc.height ||
        d->desc.depth_or_array_size != s->desc.depth_or_array_size ||
        d->desc.mip_levels != s->desc.mip_levels ||
        d->desc.sample_count != s->desc.sample_count ||
        // DirectX-Specs "Sampler Feedback": "Applications can copy
        // feedback maps using CopyResource" -- between maps of one
        // format and mip region.
        d->feedback_map != s->feedback_map ||
        (d->feedback_map &&
         (d->desc.format != s->desc.format ||
          d->desc.mip_region[0] != s->desc.mip_region[0] ||
          d->desc.mip_region[1] != s->desc.mip_region[1]))) {
        record_error(list, E_INVALIDARG, name, "incompatible resources");
        return;
    }
    rec.commands.emplace_back(
        cmd::CopyResource{d->address, dst_serial, s->address, src_serial});
    return;
}

void Frontend::record_resolve_subresource(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    // ResolveSubresource(pDst, DstSubresource, pSrc, SrcSubresource,
    //     DXGI_FORMAT Format).
    if (!st.require(!bundle && !compute && !copy)) return;
    u64 dst_serial = 0;
    u64 src_serial = 0;
    Resource* d = st.resource_ref(m.arg_ptr(1), dst_serial);
    Resource* s = st.resource_ref(m.arg_ptr(3), src_serial);
    if (d == nullptr || s == nullptr || s->desc.sample_count <= 1 ||
        d->desc.sample_count != 1) {
        record_error(list, E_INVALIDARG, name, "invalid resolve");
        return;
    }
    rec.commands.emplace_back(cmd::ResolveSubresource{
        d->address, dst_serial, m.arg32(2), s->address, src_serial,
        m.arg32(4), m.arg32(5)});
    return;
}

void Frontend::record_set_viewports(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    if (!st.require(!bundle && !compute && !copy)) return;
    const u32 count = m.arg32(1);
    const GuestAddr at = m.arg_ptr(2);
    if (count != 0 && at == 0) {
        record_error(list, E_INVALIDARG, name, "invalid viewports");
        return;
    }
    // Measured (a04 close_limits "RSSetViewports(17)"): no error; the
    // viewports past the sixteen a pipeline has are not state.
    cmd::SetViewports viewports{};
    const auto& l = layout::D3D12_VIEWPORT[m_is_64bit];
    for (u32 index = 0;
         index < std::min<u32>(count, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
         ++index) {
        const GuestAddr v = at + index * l.size;
        viewports.viewports.push_back(
            {read_f32(v + l.TopLeftX), read_f32(v + l.TopLeftY),
             read_f32(v + l.Width), read_f32(v + l.Height),
             read_f32(v + l.MinDepth), read_f32(v + l.MaxDepth)});
    }
    rec.commands.emplace_back(std::move(viewports));
    return;
}

void Frontend::record_set_scissor_rects(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    if (!st.require(!bundle && !compute && !copy)) return;
    const u32 count = m.arg32(1);
    const GuestAddr at = m.arg_ptr(2);
    if (count != 0 && at == 0) {
        record_error(list, E_INVALIDARG, name, "invalid scissor rects");
        return;
    }
    // Measured (a04 close_limits "RSSetScissorRects(17)"): as viewports.
    cmd::SetScissors scissors{};
    const auto& l = layout::D3D12_RECT[m_is_64bit];
    for (u32 index = 0;
         index < std::min<u32>(count, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
         ++index) {
        const GuestAddr r = at + index * l.size;
        scissors.rects.push_back(
            {static_cast<i32>(read_u32(r + l.left)),
             static_cast<i32>(read_u32(r + l.top)),
             static_cast<i32>(read_u32(r + l.right)),
             static_cast<i32>(read_u32(r + l.bottom))});
    }
    rec.commands.emplace_back(std::move(scissors));
    return;
}

void Frontend::record_resource_barrier(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    // ResourceBarrier(UINT NumBarriers, const D3D12_RESOURCE_BARRIER *).
    // Each barrier orders the stages its states name (StageOrder).
    // Attachment transitions and alias activation must also end a kept-open
    // render pass: ordering between encoders cannot store its pending tile
    // contents.
    // Validate every description before recording the boundary.
    if (!st.require(!bundle)) return;
    const u32 count = m.arg32(1);
    const GuestAddr at = m.arg_ptr(2);
    if (count != 0 && at == 0) {
        record_error(list, E_INVALIDARG, name, "null barrier array");
        return;
    }
    const auto& l = layout::D3D12_RESOURCE_BARRIER[m_is_64bit];
    constexpr u32 kShaderReads = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr u32 kAllStages = ::vitreo::graphics::GraphicsBackendDevice::kStagesAll;
    constexpr u32 kFragmentStage = ::vitreo::graphics::GraphicsBackendDevice::kStageFragment;
    constexpr u32 kComputeStage = ::vitreo::graphics::GraphicsBackendDevice::kStageCompute;
    bool needs_ordering = false;
    bool uav = false;
    bool attachments = false;
    bool full_attachment_scope = false;
    bool fragment_only = true;
    StageOrder order, common;
    // Gathered in per-thread scratch vectors (capacity kept), copied into
    // the Recording's barrier_textures arena once the call validates.
    // attachment_textures: transitions (attachment_transition); alias_scope:
    // aliasing-barrier endpoints (attachment_barrier).
    using WeakTexture = std::weak_ptr<::vitreo::graphics::BackendTexture2D>;
    thread_local std::vector<WeakTexture> t_attachment_textures;
    thread_local std::vector<WeakTexture> t_alias_scope;
    auto& attachment_textures = t_attachment_textures;
    auto& alias_scope = t_alias_scope;
    attachment_textures.clear();
    alias_scope.clear();
    struct ClearScratch {
        std::vector<WeakTexture>& a;
        std::vector<WeakTexture>& b;
        ~ClearScratch() {
            a.clear();
            b.clear();
        }
    } clear_scratch{attachment_textures, alias_scope};
    GuestFields<512> in(*this);
    const u32 batch = static_cast<u32>(in.kCapacity / l.size);
    for (u32 index = 0; index < count; ++index) {
        const GuestAddr b = at + index * l.size;
        if (index % batch == 0) in.load(b, std::min(batch, count - index) * l.size);
        const u32 type = in.read_u32(b + l.Type);
        const u32 flags = in.read_u32(b + l.Flags);
        if (flags > (D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY |
                     D3D12_RESOURCE_BARRIER_FLAG_END_ONLY) ||
            flags == (D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY |
                      D3D12_RESOURCE_BARRIER_FLAG_END_ONLY)) {
            record_error(list, E_INVALIDARG, name, "invalid flags");
            return;
        }
        if (type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            const GuestAddr address = in.read_pointer(b + l.Transition_pResource);
            const Resource* r = find<Resource>(address, Kind::Resource);
            if (r == nullptr) {
                record_error(list, E_INVALIDARG, name,
                             "transition of a non-resource");
                return;
            }
            const u32 subresource = in.read_u32(b + l.Transition_Subresource);
            const u32 before = in.read_u32(b + l.Transition_StateBefore);
            const u32 after = in.read_u32(b + l.Transition_StateAfter);
            // Consumers after it run in fragment stages or copies only.
            constexpr u32 kFragmentSide =
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                D3D12_RESOURCE_STATE_RENDER_TARGET |
                D3D12_RESOURCE_STATE_DEPTH_WRITE |
                D3D12_RESOURCE_STATE_DEPTH_READ |
                D3D12_RESOURCE_STATE_COPY_DEST |
                D3D12_RESOURCE_STATE_COPY_SOURCE |
                D3D12_RESOURCE_STATE_RESOLVE_DEST |
                D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
            if (after == 0 || (after & ~kFragmentSide) != 0) {
                fragment_only = false;
            }
            if (const char* why = transition_violation(*r, subresource,
                                                       before, after,
                                                       list.type)) {
                record_error(list, E_INVALIDARG, name, why);
                return;
            }
            // Learn, "Split barriers": the resource is not accessed between
            // the halves, so the second one orders for both.
            if (flags != D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) {
                order.add(stages_of_state(before), stages_of_state(after));
                common.add(common_stages_of_state(before, !r->is_buffer()),
                           common_stages_of_state(after, !r->is_buffer()));
            }
            // Both states name the same Metal shader-read access. Only
            // the D3D shader stages allowed to perform it have changed.
            needs_ordering |= flags != D3D12_RESOURCE_BARRIER_FLAG_NONE ||
                              before == 0 || after == 0 ||
                              ((before | after) & ~kShaderReads) != 0;
            // A render target or depth buffer leaving its write state:
            // what was rendered must be in the texture for what reads
            // it next (a sampled view, perhaps through a heap window,
            // or a read-only depth-stencil view of the same texture).
            // A BEGIN_ONLY half orders nothing yet (Learn, split
            // barriers); the END_ONLY half or a whole one does.
            // An attachable texture leaving UNORDERED_ACCESS is named too:
            // DiscardResource takes that state on a compute list (Learn),
            // and shader writes since must end the discard.
            constexpr u32 kAttachmentWrites =
                D3D12_RESOURCE_STATE_RENDER_TARGET |
                D3D12_RESOURCE_STATE_DEPTH_WRITE;
            constexpr u32 kAttachable = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            const bool attachable_uav =
                (before & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0 && r->texture &&
                (r->desc.flags & kAttachable) != 0;
            if (((before & kAttachmentWrites) != 0 || attachable_uav) && after != before &&
                flags != D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) {
                attachments = true;
                if ((r->committed || r->placed) && !r->reserved && r->texture)
                    attachment_textures.emplace_back(r->texture);
                else
                    full_attachment_scope = true;
            }
        } else if (type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            // Learn (D3D12_RESOURCE_UAV_BARRIER): NULL for every UAV
            // access, else a resource that can be one (measured, a04
            // close_rules "UAV barrier on UPLOAD buffer").
            const GuestAddr address = in.read_pointer(b + l.UAV_pResource);
            if (address != 0) {
                const Resource* r = find<Resource>(address, Kind::Resource);
                if (r == nullptr ||
                    (r->desc.flags &
                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
                    record_error(list, E_INVALIDARG, name,
                                 "UAV barrier on a resource without UAVs");
                    return;
                }
            }
            uav = true;
            order.add(kAllStages, kAllStages);
            common.add(kComputeStage, kComputeStage);
            needs_ordering = true;
            fragment_only = false;
        } else if (type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            // Learn (D3D12_RESOURCE_ALIASING_BARRIER): placed or reserved
            // resources, or NULL (measured, a04 close_rules "aliasing
            // barrier committed/NULL").
            bool known_alias_scope = true;
            std::vector<std::weak_ptr<::vitreo::graphics::BackendTexture2D>> alias_textures;
            for (const u32 offset : {l.Aliasing_pResourceBefore,
                                     l.Aliasing_pResourceAfter}) {
                const GuestAddr address = in.read_pointer(b + offset);
                if (address == 0) {
                    known_alias_scope = false;
                    continue;
                }
                const Resource* r = find<Resource>(address, Kind::Resource);
                if (r == nullptr || r->committed) {
                    record_error(list, E_INVALIDARG, name,
                                 "aliasing barrier on a committed resource");
                    return;
                }
                if (r->placed && !r->reserved && r->texture)
                    alias_textures.emplace_back(r->texture);
                else
                    known_alias_scope = false;
            }
            // NULL/unknown endpoints are wildcard boundaries. For two
            // known placed textures, order the union of both allocation
            // ranges; different native roots alone do not prove safety.
            attachments = true;
            order.add(kAllStages, kAllStages);
            // Learn: the resource activated must be initialized before it is
            // read: by a clear, a discard, a copy, drawing or a dispatch.
            common.add(kAllStages, kFragmentStage | kComputeStage);
            needs_ordering = true;
            fragment_only = false;
            if (known_alias_scope)
                alias_scope.insert(alias_scope.end(), alias_textures.begin(),
                                   alias_textures.end());
            else
                full_attachment_scope = true;
        } else {
            record_error(list, E_INVALIDARG, name, "invalid barrier type");
            return;
        }
    }
    if (full_attachment_scope) {
        attachment_textures.clear();
        alias_scope.clear();
    }
    if (needs_ordering)
        rec.commands.emplace_back(cmd::Barrier{
            uav, attachments,
            rec.barrier_textures.append(attachment_textures.begin(),
                                        attachment_textures.size()),
            fragment_only,
            rec.barrier_textures.append(alias_scope.begin(), alias_scope.size()), false, order, common});
    return;
}

void Frontend::record_execute_bundle(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    if (!st.require(!bundle && !compute && !copy)) return;
    CommandList* child = find<CommandList>(m.arg_ptr(1), Kind::CommandList);
    // Learn: the bundle must be closed, and a bundle, and error-free.
    if (child == nullptr ||
        child->type != D3D12_COMMAND_LIST_TYPE_BUNDLE || !child->closed ||
        child->record_error != 0) {
        record_error(list, E_INVALIDARG, name, "not a closed bundle");
        return;
    }
    if (child->heaps_set && child->heaps != list.heaps) {
        record_error(list, E_INVALIDARG, name,
                     "the bundle's descriptor heaps differ from the caller's");
        return;
    }
    rec.graphics_writes = rec.graphics_writes || child->recording->graphics_writes;
    rec.vertex_textures = rec.vertex_textures || child->recording->vertex_textures;
    rec.commands.emplace_back(cmd::ExecuteBundle{child->recording});
    return;
}

void Frontend::record_set_descriptor_heaps(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool copy = st.copy;
    const usize pointer_size = st.pointer_size;
    // SetDescriptorHeaps(UINT NumDescriptorHeaps,
    //     ID3D12DescriptorHeap *const *ppDescriptorHeaps): at most one
    // CBV/SRV/UAV and one sampler heap, both shader visible (Learn).
    if (!st.require(!copy)) return;
    const u32 count = m.arg32(1);
    const GuestAddr array = m.arg_ptr(2);
    cmd::SetDescriptorHeaps heaps{};
    for (u32 index = 0; index < count; ++index) {
        GuestAddr address = 0;
        (void)read_pointer(array + index * pointer_size, address);
        DescriptorHeap* heap =
            find<DescriptorHeap>(address, Kind::DescriptorHeap);
        if (heap == nullptr || heap->type > D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ||
            (heap->flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0 ||
            heaps.heaps[heap->type] != 0) {
            record_error(list, E_INVALIDARG, name, "invalid heap set");
            return;
        }
        heaps.heaps[heap->type] = heap->address;
        heaps.serials[heap->type] = heap->serial;
    }
    list.heaps = heaps.heaps;
    list.heaps_set = true;
    rec.commands.emplace_back(heaps);
    return;
}

void Frontend::record_set_root_signature(CommandListRecordState& st) {
    using S = GraphicsCommandListSlot;
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const usize slot = st.slot;
    const char* name = st.name;
    const bool compute = st.compute;
    const bool copy = st.copy;
    const bool is_compute = slot == S::SetComputeRootSignature;
    if (!st.require(!copy && (is_compute || !compute))) return;
    const GuestAddr address = m.arg_ptr(1);
    u64 serial = 0;
    if (address != 0) {
        RootSignature* root =
            find<RootSignature>(address, Kind::RootSignature);
        if (root == nullptr) {
            record_error(list, E_INVALIDARG, name, "not a root signature");
            return;
        }
        serial = root->serial;
    }
    rec.commands.emplace_back(
        cmd::SetRootSignature{is_compute, address, serial});
    return;
}

void Frontend::record_set_root_constants(CommandListRecordState& st) {
    using S = GraphicsCommandListSlot;
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const usize slot = st.slot;
    const char* name = st.name;
    const bool compute = st.compute;
    const bool copy = st.copy;
    // (UINT RootParameterIndex, UINT Num32BitValuesToSet,
    //  const void *pSrcData, UINT DestOffsetIn32BitValues)
    const bool is_compute = slot == S::SetComputeRoot32BitConstants;
    if (!st.require(!copy && (is_compute || !compute))) return;
    const u32 count = m.arg32(2);
    const GuestAddr data = m.arg_ptr(3);
    if (count > 64 || (count != 0 && data == 0)) {
        record_error(list, E_INVALIDARG, name, "invalid constants");
        return;
    }
    u32* const values = rec.root_constants.allocate(count);
    if (count != 0 &&
        m_memory.read_bytes(data, reinterpret_cast<Byte*>(values), count * 4u)
            .is_err()) {
        record_error(list, E_INVALIDARG, name, "unreadable constants");
        return;
    }
    rec.commands.emplace_back(cmd::SetRootConstants{
        is_compute, m.arg32(1), m.arg32(4), std::span<const u32>(values, count)});
    return;
}

void Frontend::record_set_root_view(CommandListRecordState& st) {
    using S = GraphicsCommandListSlot;
    Marshaler& m = st.m;
    Recording& rec = st.rec;
    const usize slot = st.slot;
    const bool compute = st.compute;
    const bool copy = st.copy;
    // (UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS by value)
    const bool is_compute = slot == S::SetComputeRootConstantBufferView ||
                            slot == S::SetComputeRootShaderResourceView ||
                            slot == S::SetComputeRootUnorderedAccessView;
    if (!st.require(!copy && (is_compute || !compute))) return;
    const u32 type =
        slot <= S::SetGraphicsRootConstantBufferView
            ? D3D12_ROOT_PARAMETER_TYPE_CBV
            : slot <= S::SetGraphicsRootShaderResourceView
                  ? D3D12_ROOT_PARAMETER_TYPE_SRV
                  : D3D12_ROOT_PARAMETER_TYPE_UAV;
    usize next = 0;
    const u64 va = read_arg_u64(m, m_is_64bit, 2, next);
    rec.commands.emplace_back(
        cmd::SetRootView{is_compute, m.arg32(1), type, va});
    return;
}

void Frontend::record_set_index_buffer(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool compute = st.compute;
    const bool copy = st.copy;
    if (!st.require(!compute && !copy)) return;
    const GuestAddr view = m.arg_ptr(1);
    cmd::SetIndexBuffer ib{0, 0, 0};
    if (view != 0) {
        const auto& l = layout::D3D12_INDEX_BUFFER_VIEW[m_is_64bit];
        const GuestFields<16> in(*this, view, l.size);
        ib.va = in.read_u64(view + l.BufferLocation);
        ib.size = in.read_u32(view + l.SizeInBytes);
        ib.format = in.read_u32(view + l.Format);
        // Learn: R16_UINT or R32_UINT.
        if (ib.format != DXGI_FORMAT_R16_UINT &&
            ib.format != DXGI_FORMAT_R32_UINT) {
            record_error(list, E_INVALIDARG, name, "index format");
            return;
        }
    }
    rec.commands.emplace_back(ib);
    return;
}

void Frontend::record_set_vertex_buffers(CommandListRecordState& st) {
    Marshaler& m = st.m;
    Recording& rec = st.rec;
    const bool compute = st.compute;
    const bool copy = st.copy;
    // IASetVertexBuffers(UINT StartSlot, UINT NumViews,
    //     const D3D12_VERTEX_BUFFER_VIEW *pViews); null views unbind.
    if (!st.require(!compute && !copy)) return;
    const u32 start = m.arg32(1);
    const u32 count = m.arg32(2);
    const GuestAddr views = m.arg_ptr(3);
    // Measured (a04 close_limits "IASetVertexBuffers(0, 33)",
    // "(31, 2)"): no error; slots past the 32 the input assembler has
    // are not state.
    const u32 slots = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
    const u32 kept = start >= slots ? 0u : std::min(count, slots - start);
    const auto& l = layout::D3D12_VERTEX_BUFFER_VIEW[m_is_64bit];
    VertexBufferView* const out = rec.vertex_buffers.allocate(kept);
    if (views == 0) {
        std::fill_n(out, kept, VertexBufferView{});
    } else {
        const GuestFields<D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT * 16u> in(*this, views,
                                                                            kept * l.size);
        for (u32 index = 0; index < kept; ++index) {
            const GuestAddr at = views + index * l.size;
            out[index] = {in.read_u64(at + l.BufferLocation), in.read_u32(at + l.SizeInBytes),
                          in.read_u32(at + l.StrideInBytes)};
        }
    }
    rec.commands.emplace_back(
        cmd::SetVertexBuffers{start, std::span<const VertexBufferView>(out, kept)});
    return;
}

void Frontend::record_so_set_targets(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    // SOSetTargets(UINT StartSlot, UINT NumViews,
    //     const D3D12_STREAM_OUTPUT_BUFFER_VIEW *pViews).
    // Learn (D3D12_STREAM_OUTPUT_BUFFER_VIEW): BufferFilledSizeLocation
    // is the GPU virtual address of a 32-bit byte count. It is not used
    // when SizeInBytes is 0. A null view list unbinds from StartSlot.
    // The debug layer (Learn, "Stream Output Counters") requires the
    // filled-size offset to be a multiple of 4 and to lie in a buffer.
    if (!st.require(!bundle && !compute && !copy)) return;
    const u32 start = m.arg32(1);
    const u32 count = m.arg32(2);
    const GuestAddr views = m.arg_ptr(3);
    if (count > D3D12_SO_BUFFER_SLOT_COUNT ||
        static_cast<u64>(start) + count > D3D12_SO_BUFFER_SLOT_COUNT) {
        record_error(list, E_INVALIDARG, name, "stream-output slot");
        return;
    }
    const auto in_buffer = [&](u64 va, u64 bytes) {
        if (bytes == 0 || va > ~u64{0} - (bytes - 1)) return false;
        return any_object([&](const Object& object) {
            if (object.kind != Kind::Resource) return false;
            const auto& resource = static_cast<const Resource&>(object);
            if (!resource.is_buffer() || resource.buffer() == nullptr) return false;
            const u64 base = resource.gpu_va();
            const u64 width = resource.reserved_va
                                  ? resource.reserved_va->resource_bytes
                                  : resource.desc.width;
            return base != 0 && va >= base && va - base <= width &&
                   bytes <= width - (va - base);
        });
    };
    cmd::SetStreamOutput set{start, {}};
    const auto& view_layout =
        layout::D3D12_STREAM_OUTPUT_BUFFER_VIEW[m_is_64bit];
    for (u32 index = 0; index < count; ++index) {
        cmd::SetStreamOutput::View view{};
        if (views != 0) {
            const GuestAddr at = views + index * view_layout.size;
            const u64 location = read_u64(at + view_layout.BufferLocation);
            const u64 size = read_u64(at + view_layout.SizeInBytes);
            const u64 filled =
                read_u64(at + view_layout.BufferFilledSizeLocation);
            if (size != 0) {
                if ((location & 3u) != 0 || (filled & 3u) != 0) {
                    record_error(list, E_INVALIDARG, name,
                                 "stream-output location is not 4-byte "
                                 "aligned");
                    return;
                }
                if (!in_buffer(location, size)) {
                    record_error(list, E_INVALIDARG, name,
                                 "stream-output buffer is not a buffer");
                    return;
                }
                if (filled == 0 || !in_buffer(filled, 4)) {
                    record_error(list, E_INVALIDARG, name,
                                 "BufferFilledSizeLocation is not in a "
                                 "buffer");
                    return;
                }
                view.bound = true;
                view.data_va = location;
                view.size = size;
                view.filled_va = filled;
            }
        }
        set.views.push_back(view);
    }
    rec.commands.emplace_back(std::move(set));
    return;
}

void Frontend::record_set_render_targets(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    const usize pointer_size = st.pointer_size;
    // OMSetRenderTargets(UINT NumRenderTargetDescriptors,
    //     const D3D12_CPU_DESCRIPTOR_HANDLE *pRenderTargetDescriptors,
    //     BOOL RTsSingleHandleToDescriptorRange,
    //     const D3D12_CPU_DESCRIPTOR_HANDLE *pDepthStencilDescriptor).
    if (!st.require(!bundle && !compute && !copy)) return;
    const u32 count = m.arg32(1);
    const GuestAddr handles = m.arg_ptr(2);
    const bool single_range = m.arg32(3) != 0;
    const GuestAddr dsv_handle = m.arg_ptr(4);
    // Measured (a04 close_limits "OMSetRenderTargets(9 RTVs)"): an
    // invalid call.
    if (count > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        record_error(list, E_FAIL, name, "more than 8 render targets");
        return;
    }
    if (count != 0 && handles == 0) {
        record_error(list, E_INVALIDARG, name, "invalid render targets");
        return;
    }
    cmd::SetRenderTargets targets{};
    targets.count = count;
    GuestAddr first = 0;
    if (count != 0 && !read_pointer(handles, first)) return;
    for (u32 index = 0; index < count; ++index) {
        GuestAddr handle = 0;
        if (single_range) {
            handle = first + static_cast<GuestAddr>(index) *
                                 descriptor_increment();
        } else if (!read_pointer(handles + index * pointer_size, handle)) {
            return;
        }
        if (!snapshot_cpu_descriptor(handle, DescriptorType::Rtv,
                                     targets.rtvs[index])) {
            record_error(list, E_INVALIDARG, name, "not an RTV descriptor");
            return;
        }
    }
    if (dsv_handle != 0) {
        GuestAddr handle = 0;
        if (!read_pointer(dsv_handle, handle) ||
            !snapshot_cpu_descriptor(handle, DescriptorType::Dsv,
                                     targets.dsv)) {
            record_error(list, E_INVALIDARG, name, "not a DSV descriptor");
            return;
        }
        targets.has_dsv = true;
    }
    rec.commands.emplace_back(
        cmd::BindRenderTargets{rec.render_targets.append(&targets, 1).data()});
    return;
}

void Frontend::record_clear_depth_stencil_view(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    // ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS,
    //     FLOAT Depth, UINT8 Stencil, UINT NumRects, const D3D12_RECT *).
    if (!st.require(!bundle && !compute && !copy)) return;
    cmd::ClearDepthStencil clear{};
    if (!snapshot_cpu_descriptor(m.arg_ptr(1), DescriptorType::Dsv,
                                 clear.dsv)) {
        record_error(list, E_INVALIDARG, name, "not a DSV descriptor");
        return;
    }
    clear.flags = m.arg32(2);
    clear.depth = m.arg_f32(3);
    clear.stencil = static_cast<u8>(m.arg32(4));
    const u32 count = m.arg32(5);
    const GuestAddr rects = m.arg_ptr(6);
    const auto& l = layout::D3D12_RECT[m_is_64bit];
    for (u32 index = 0; index < count && rects != 0; ++index) {
        const GuestAddr r = rects + index * l.size;
        clear.rects.push_back({static_cast<i32>(read_u32(r + l.left)),
                               static_cast<i32>(read_u32(r + l.top)),
                               static_cast<i32>(read_u32(r + l.right)),
                               static_cast<i32>(read_u32(r + l.bottom))});
    }
    rec.commands.emplace_back(std::move(clear));
    return;
}

void Frontend::record_clear_render_target_view(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    // ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE,
    //     const FLOAT ColorRGBA[4], UINT NumRects, const D3D12_RECT *).
    if (!st.require(!bundle && !compute && !copy)) return;
    cmd::ClearRenderTarget clear{};
    if (!snapshot_cpu_descriptor(m.arg_ptr(1), DescriptorType::Rtv,
                                 clear.rtv)) {
        record_error(list, E_INVALIDARG, name, "not an RTV descriptor");
        return;
    }
    const GuestAddr color = m.arg_ptr(2);
    for (u32 c = 0; c < 4; ++c) clear.color[c] = read_f32(color + c * 4);
    const u32 count = m.arg32(3);
    const GuestAddr rects = m.arg_ptr(4);
    const auto& l = layout::D3D12_RECT[m_is_64bit];
    for (u32 index = 0; index < count && rects != 0; ++index) {
        const GuestAddr r = rects + index * l.size;
        clear.rects.push_back({static_cast<i32>(read_u32(r + l.left)),
                               static_cast<i32>(read_u32(r + l.top)),
                               static_cast<i32>(read_u32(r + l.right)),
                               static_cast<i32>(read_u32(r + l.bottom))});
    }
    rec.commands.emplace_back(std::move(clear));
    return;
}

void Frontend::record_clear_unordered_access_view(CommandListRecordState& st) {
    using S = GraphicsCommandListSlot;
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const usize slot = st.slot;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool copy = st.copy;
    // (D3D12_GPU_DESCRIPTOR_HANDLE ViewGPUHandleInCurrentHeap -- two
    //  slots on x86, D3D12_CPU_DESCRIPTOR_HANDLE ViewCPUHandle,
    //  ID3D12Resource *pResource, const UINT/FLOAT Values[4],
    //  UINT NumRects, const D3D12_RECT *pRects).
    if (!st.require(!bundle && !copy)) return;
    usize next = 0;
    (void)read_arg_u64(m, m_is_64bit, 1, next);
    cmd::ClearUnorderedAccess clear{};
    clear.is_float = slot == S::ClearUnorderedAccessViewFloat;
    if (!snapshot_cpu_descriptor(m.arg_ptr(next), DescriptorType::Uav,
                                 clear.uav) ||
        clear.uav.type != DescriptorType::Uav ||
        clear.uav.resource != m.arg_ptr(next + 1)) {
        record_error(list, E_INVALIDARG, name,
                     "not a UAV descriptor of pResource");
        return;
    }
    const GuestAddr values = m.arg_ptr(next + 2);
    for (u32 c = 0; c < 4; ++c) clear.values[c] = read_u32(values + c * 4);
    const u32 count = m.arg32(next + 3);
    const GuestAddr rects = m.arg_ptr(next + 4);
    const auto& l = layout::D3D12_RECT[m_is_64bit];
    for (u32 index = 0; index < count && rects != 0; ++index) {
        const GuestAddr r = rects + index * l.size;
        clear.rects.push_back({static_cast<i32>(read_u32(r + l.left)),
                               static_cast<i32>(read_u32(r + l.top)),
                               static_cast<i32>(read_u32(r + l.right)),
                               static_cast<i32>(read_u32(r + l.bottom))});
    }
    rec.commands.emplace_back(std::move(clear));
    return;
}

void Frontend::record_discard_resource(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    // DiscardResource(pResource, const D3D12_DISCARD_REGION *): the
    // contents become undefined. Keeping them is one of the defined
    // outcomes, so only whole subresources are passed on (to skip an
    // attachment's load); a discard of rectangles keeps everything.
    if (!st.require(!bundle)) return;
    u64 serial = 0;
    Resource* r = st.resource_ref(m.arg_ptr(1), serial);
    if (r == nullptr) {
        record_error(list, E_INVALIDARG, name, "not a resource");
        return;
    }
    const u64 total = r->subresource_count();
    u32 first = 0;
    u64 count = total;
    // D3D12_DISCARD_REGION {UINT NumRects; const D3D12_RECT *pRects;
    // UINT FirstSubresource; UINT NumSubresources}: the subresources
    // exist, and rectangles name one subresource (measured, a07
    // discard: 0..3 with a rect and index 4 of 4 are E_INVALIDARG).
    if (const GuestAddr region = m.arg_ptr(2); region != 0) {
        const auto& l = layout::D3D12_DISCARD_REGION[m_is_64bit];
        const u32 rects = read_u32(region + l.NumRects);
        first = read_u32(region + l.FirstSubresource);
        count = read_u32(region + l.NumSubresources);
        if (static_cast<u64>(first) + count > total ||
            (rects != 0 && count > 1)) {
            record_error(list, E_INVALIDARG, name,
                         "subresources out of range / rects on several");
            return;
        }
        if (rects != 0) return;
    }
    if (r->is_buffer() || count == 0) return;
    rec.commands.emplace_back(cmd::DiscardResource{
        r->address, serial, first, static_cast<u32>(count)});
}

void Frontend::record_event(CommandListRecordState& st) {
    using S = GraphicsCommandListSlot;
    Marshaler& m = st.m;
    Recording& rec = st.rec;
    const usize slot = st.slot;
    // (UINT Metadata, const void *pData, UINT Size). Metadata 1
    // (PIX_EVENT_UNICODE_VERSION) is a wide string, 0 ANSI; anything else
    // is an opaque PIX blob.
    const u32 metadata = m.arg32(1);
    const GuestAddr data = m.arg_ptr(2);
    const u32 size = m.arg32(3);
    std::string label;
    if (data != 0 && metadata == 0) {
        const auto text = m.read_ansi_string(data, std::min(size, 256u));
        if (text.is_ok()) label = text.value();
    } else if (data != 0 && metadata == 1) {
        for (u32 index = 0; index + 1 < size && index < 512; index += 2) {
            const auto unit = m_memory.read_u16(data + index);
            if (!unit.is_ok() || unit.value() == 0) break;
            label.push_back(unit.value() < 0x80
                                ? static_cast<char>(unit.value())
                                : '?');
        }
    }
    rec.commands.emplace_back(
        cmd::Event{slot == S::SetMarker ? 0u : 1u, std::move(label)});
    return;
}

void Frontend::record_set_predication(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool copy = st.copy;
    // SetPredication(ID3D12Resource *pBuffer, UINT64 AlignedBufferOffset,
    //     D3D12_PREDICATION_OP Operation). A null buffer turns predication
    //     off, the state every list starts in. Measured (a06
    //     predication): the offset is 8-byte aligned, the op one of the
    //     two, any heap type will do.
    if (!st.require(!bundle && !copy)) return;
    usize next = 0;
    const GuestAddr buffer = m.arg_ptr(1);
    const u64 offset = read_arg_u64(m, m_is_64bit, 2, next);
    const u32 op = m.arg32(next);
    if (buffer == 0) {
        rec.commands.emplace_back(cmd::SetPredication{0, 0, 0, 0});
        return;
    }
    u64 serial = 0;
    Resource* r = st.resource_ref(buffer, serial);
    if (r == nullptr || !r->is_buffer() || offset % 8 != 0 ||
        offset > r->desc.width || r->desc.width - offset < 8 ||
        op > D3D12_PREDICATION_OP_NOT_EQUAL_ZERO) {
        record_error(list, E_INVALIDARG, name, "invalid predicate");
        return;
    }
    rec.commands.emplace_back(cmd::SetPredication{buffer, serial, offset, op});
    return;
}

void Frontend::record_query(CommandListRecordState& st) {
    using S = GraphicsCommandListSlot;
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const usize slot = st.slot;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    // (ID3D12QueryHeap *pQueryHeap, D3D12_QUERY_TYPE Type, UINT Index).
    const bool begin = slot == S::BeginQuery;
    QueryHeap* heap = find<QueryHeap>(m.arg_ptr(1), Kind::QueryHeap);
    const u32 type = m.arg32(2);
    const u32 index = m.arg32(3);
    if (heap == nullptr || index >= heap->count ||
        !query_type_fits(heap->type, type)) {
        record_error(list, E_INVALIDARG, name, "query type / heap / index");
        return;
    }
    // Learn (Queries): a timestamp is only ended; copy lists take only
    // timestamps (COPY_QUEUE_TIMESTAMP heaps), compute lists no
    // occlusion; bundles no queries at all.
    const bool timestamp = type == D3D12_QUERY_TYPE_TIMESTAMP;
    // Measured (a04 close_rules): a query on the wrong list type is an
    // invalid call (E_FAIL), a bad heap / index an invalid argument.
    if (bundle || (copy && !timestamp) ||
        (compute && (type == D3D12_QUERY_TYPE_OCCLUSION ||
                     type == D3D12_QUERY_TYPE_BINARY_OCCLUSION))) {
        record_error(list, E_FAIL, name,
                     "query not valid on this list type");
        return;
    }
    if ((timestamp && begin) ||
        (copy != (heap->type == D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP) &&
         timestamp)) {
        record_error(list, E_INVALIDARG, name, "query heap / type");
        return;
    }
    if (!timestamp) {
        const std::pair<GuestAddr, u32> key{heap->address, index};
        auto& open = list.open_queries;
        const auto it = std::find(open.begin(), open.end(), key);
        if (begin == (it != open.end())) {
            record_error(list, E_FAIL, name,
                         begin ? "query already begun" : "query not begun");
            return;
        }
        if (begin) {
            open.push_back(key);
        } else {
            open.erase(it);
        }
    }
    rec.commands.emplace_back(
        cmd::Query{heap->address, heap->serial, type, index, begin});
    return;
}

void Frontend::record_resolve_query_data(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    // ResolveQueryData(pQueryHeap, Type, UINT StartIndex,
    //     UINT NumQueries, ID3D12Resource *pDestinationBuffer,
    //     UINT64 AlignedDestinationBufferOffset).
    if (!st.require(!bundle)) return;
    QueryHeap* heap = find<QueryHeap>(m.arg_ptr(1), Kind::QueryHeap);
    const u32 type = m.arg32(2);
    const u32 start = m.arg32(3);
    const u32 count = m.arg32(4);
    usize next = 0;
    const GuestAddr dst = m.arg_ptr(5);
    const u64 offset = read_arg_u64(m, m_is_64bit, 6, next);
    u64 dst_serial = 0;
    Resource* d = st.resource_ref(dst, dst_serial);
    const u64 element = query_result_bytes(type);
    if (heap == nullptr || d == nullptr || !d->is_buffer() ||
        !query_type_fits(heap->type, type) || start > heap->count ||
        count > heap->count - start || offset % 8 != 0 ||
        offset > d->desc.width ||
        static_cast<u64>(count) * element > d->desc.width - offset) {
        record_error(list, E_INVALIDARG, name, "invalid resolve");
        return;
    }
    if (count == 0) return;
    rec.commands.emplace_back(cmd::ResolveQuery{
        heap->address, heap->serial, type, start, count, dst, dst_serial,
        offset});
    return;
}

void Frontend::record_execute_indirect(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool compute = st.compute;
    const bool copy = st.copy;
    // ExecuteIndirect(ID3D12CommandSignature *, UINT MaxCommandCount,
    //     ID3D12Resource *pArgumentBuffer, UINT64 ArgumentBufferOffset,
    //     ID3D12Resource *pCountBuffer, UINT64 CountBufferOffset).
    if (!st.require(!copy)) return;
    CommandSignature* signature =
        find<CommandSignature>(m.arg_ptr(1), Kind::CommandSignature);
    const u32 max_count = m.arg32(2);
    const GuestAddr args = m.arg_ptr(3);
    usize next = 0;
    const u64 args_offset = read_arg_u64(m, m_is_64bit, 4, next);
    const GuestAddr count_buffer = m.arg_ptr(next);
    const u64 count_offset = read_arg_u64(m, m_is_64bit, next + 1, next);
    u64 args_serial = 0;
    u64 count_serial = 0;
    Resource* a = st.resource_ref(args, args_serial);
    Resource* c = count_buffer != 0 ? st.resource_ref(count_buffer, count_serial)
                                    : nullptr;
    const bool draws =
        signature != nullptr &&
        signature->arguments.back().type != D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    // ExecuteIndirect's public range is the logical resource, not its heap.
    // Windows a51_indirect_ranges: final packed arguments must fit, but the
    // final stride padding need not. Zero MaxCommandCount checks alignment
    // and count-buffer bounds without reading any argument bytes.
    const bool args_fit = signature != nullptr && a != nullptr &&
        (max_count == 0 ||
         (args_offset <= a->desc.width &&
          signature->command_bytes <= a->desc.width - args_offset &&
          static_cast<u64>(max_count - 1) * signature->byte_stride <=
              a->desc.width - args_offset - signature->command_bytes));
    if (signature == nullptr || a == nullptr || !a->is_buffer() ||
        args_offset % 4 != 0 || !args_fit ||
        (count_buffer != 0 &&
         (c == nullptr || !c->is_buffer() || count_offset % 4 != 0 ||
          count_offset > c->desc.width || c->desc.width - count_offset < 4)) ||
        (draws && compute)) {
        record_error(list, E_INVALIDARG, name, "invalid indirect execution");
        return;
    }
    rec.commands.emplace_back(cmd::ExecuteIndirect{
        signature->address, signature->serial, max_count, args,
        args_serial, args_offset, count_buffer, count_serial,
        count_offset});
    return;
}

void Frontend::record_copy_tiles(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    // CopyTiles(pTiledResource, pTileRegionStartCoordinate,
    //     pTileRegionSize, pBuffer, UINT64 BufferStartOffsetInBytes,
    //     Flags). void. Learn: copies bytes between a buffer and the
    //     tiles of a reserved resource. The buffer holds each tile's
    //     texels linear within 64 KiB, and exactly one direction flag
    //     says which way (NO_HAZARD may be set with it). An invalid call
    //     fails the list at Close with E_INVALIDARG, as does a region
    //     reaching packed mips. Volume tiles (no tier 3) and a tile the
    //     backend cannot copy stay UNIMPLEMENTED and fail the same way.
    if (!st.require(!bundle)) return;
    const GuestAddr tiled_address = m.arg_ptr(1);
    const GuestAddr coordinate = m.arg_ptr(2);
    const GuestAddr size_address = m.arg_ptr(3);
    const GuestAddr buffer_address = m.arg_ptr(4);
    usize next = 0;
    const u64 offset = read_arg_u64(m, m_is_64bit, 5, next);
    const u32 flags = m.arg32(next);
    u64 tiled_serial = 0;
    Resource* tiled = st.resource_ref(tiled_address, tiled_serial);
    if (tiled == nullptr || !tiled->reserved || tiled->tiles == nullptr) {
        record_error(list, E_INVALIDARG, name, "not a reserved resource");
        return;
    }
    constexpr u32 kToTiled =
        D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE;
    constexpr u32 kToLinear =
        D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER;
    const u32 direction = flags & (kToTiled | kToLinear);
    if ((direction != kToTiled && direction != kToLinear) ||
        (flags & ~(kToTiled | kToLinear | D3D12_TILE_COPY_FLAG_NO_HAZARD)) !=
            0) {
        record_error(list, E_INVALIDARG, name, "invalid CopyTiles flags");
        return;
    }
    u64 buffer_serial = 0;
    Resource* linear = st.resource_ref(buffer_address, buffer_serial);
    if (linear == nullptr || !linear->is_buffer() || linear->reserved ||
        linear->buffer() == nullptr) {
        record_error(list, E_INVALIDARG, name, "not a linear buffer");
        return;
    }
    if (tiled->desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
        tiled->texture3d != nullptr) {
        unimplemented("ID3D12GraphicsCommandList::CopyTiles", "volume tiles");
        record_error(list, E_INVALIDARG, name, "volume tiles");
        return;
    }
    TileCoordinate at{};
    TileRegion region{};
    std::vector<u32> indices;
    if (coordinate == 0 || size_address == 0 ||
        !read_tile_coordinate(m_memory, coordinate, at) ||
        !read_tile_region(m_memory, size_address, region) ||
        !guest_tile_region(*tiled, at.x, at.y, at.z, at.subresource,
                           region.num_tiles, region.use_box, region.width,
                           region.height, region.depth, true, indices) ||
        indices.size() > ~0ull / ::vitreo::graphics::BACKEND_TILE_BYTES) {
        record_error(list, E_INVALIDARG, name, "invalid tile region");
        return;
    }
    const u64 span =
        static_cast<u64>(indices.size()) * ::vitreo::graphics::BACKEND_TILE_BYTES;
    if (offset > linear->desc.width || span > linear->desc.width - offset) {
        record_error(list, E_INVALIDARG, name, "linear buffer overrun");
        return;
    }
    cmd::CopyTiles command{};
    command.tiled = tiled_address;
    command.tiled_serial = tiled_serial;
    command.buffer = buffer_address;
    command.buffer_serial = buffer_serial;
    command.to_tiled = direction == kToTiled;
    // D3D11.3 5.9.2.8.5: CopyTiles cannot reach packed mips; use the
    // ordinary copies for them.
    if (!tiled->tiles->buffer && tiled->tiles->packed_tiles != 0) {
        const u32 per_slice = tiled->tiles->tiles_per_slice;
        const u32 packed_start = per_slice - tiled->tiles->packed_tiles;
        for (const u32 index : indices) {
            if (per_slice != 0 && index % per_slice >= packed_start) {
                record_error(list, E_INVALIDARG, name, "packed mip tiles");
                return;
            }
        }
    }
    // Mappings are the queue's and may change before this list runs, so
    // a tile unmapped now is still copied: a read of an unmapped tile
    // gives zeros and a write to one is dropped (D3D11.3 5.9.4.1/5.9.4.2;
    // the backend's blits do the same, test_tiled_resources_gpu).
    const char* gap = nullptr;
    for (usize i = 0; i < indices.size(); ++i) {
        cmd::CopyTile piece{};
        const char* why = nullptr;
        if (!describe_copy_tile(
                *tiled, indices[i],
                offset + static_cast<u64>(i) * ::vitreo::graphics::BACKEND_TILE_BYTES,
                piece, why)) {
            gap = why != nullptr ? why : "tile the backend cannot copy";
            break;
        }
        command.tiles.push_back(piece);
    }
    if (gap != nullptr) {
        unimplemented("ID3D12GraphicsCommandList::CopyTiles", gap);
        record_error(list, E_INVALIDARG, name, gap);
        return;
    }
    rec.commands.emplace_back(std::move(command));
    return;
}

void Frontend::record_atomic_copy_buffer(CommandListRecordState& st) {
    using S = GraphicsCommandListSlot;
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const usize slot = st.slot;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const usize pointer_size = st.pointer_size;
    // (pDstBuffer, UINT64 DstOffset, pSrcBuffer, UINT64 SrcOffset,
    //  UINT Dependencies, ID3D12Resource *const *ppDependentResources,
    //  const D3D12_SUBRESOURCE_RANGE_UINT64 *). One 4 / 8-byte value,
    //  copied in order with every earlier write of the source and the
    //  dependent resources -- which the one backend stream guarantees --
    //  and as one unit (a single aligned blit element).
    if (!st.require(!bundle)) return;
    const u64 bytes = slot == S::AtomicCopyBufferUINT ? 4u : 8u;
    usize next = 0;
    const GuestAddr dst = m.arg_ptr(1);
    const u64 dst_offset = read_arg_u64(m, m_is_64bit, 2, next);
    const GuestAddr src = m.arg_ptr(next);
    const u64 src_offset = read_arg_u64(m, m_is_64bit, next + 1, next);
    const u32 dependencies = m.arg32(next);
    const GuestAddr dependents = m.arg_ptr(next + 1);
    u64 dst_serial = 0;
    u64 src_serial = 0;
    Resource* d = st.resource_ref(dst, dst_serial);
    Resource* s = st.resource_ref(src, src_serial);
    bool valid = d != nullptr && s != nullptr && d->is_buffer() &&
                 s->is_buffer() && dst_offset % bytes == 0 &&
                 src_offset % bytes == 0 && dst_offset <= d->desc.width &&
                 d->desc.width - dst_offset >= bytes &&
                 src_offset <= s->desc.width &&
                 s->desc.width - src_offset >= bytes &&
                 dependencies <= 31 &&
                 (dependencies == 0 || dependents != 0);
    for (u32 index = 0; valid && index < dependencies; ++index) {
        GuestAddr dependent = 0;
        valid = read_pointer(dependents + index * pointer_size, dependent) &&
                find<Resource>(dependent, Kind::Resource) != nullptr;
    }
    if (!valid) {
        record_error(list, E_INVALIDARG, name, "invalid atomic copy");
        return;
    }
    rec.commands.emplace_back(cmd::CopyBufferRegion{
        dst, dst_serial, dst_offset, src, src_serial, src_offset, bytes});
    return;
}

void Frontend::record_resolve_subresource_region(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    // ResolveSubresourceRegion(pDst, DstSubresource, DstX, DstY, pSrc,
    //     SrcSubresource, D3D12_RECT *pSrcRect, DXGI_FORMAT Format,
    //     D3D12_RESOLVE_MODE ResolveMode).
    if (!st.require(!bundle && !compute && !copy)) return;
    u64 dst_serial = 0;
    u64 src_serial = 0;
    Resource* d = st.resource_ref(m.arg_ptr(1), dst_serial);
    Resource* s = st.resource_ref(m.arg_ptr(5), src_serial);
    const u32 mode = m.arg32(9);
    if (d == nullptr || s == nullptr || mode > D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK) {
        record_error(list, E_INVALIDARG, name, "invalid resolve");
        return;
    }
    if (mode == D3D12_RESOLVE_MODE_ENCODE_SAMPLER_FEEDBACK ||
        mode == D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK) {
        record_feedback_transcode(list, rec, m, *d, dst_serial, *s, src_serial, mode);
        return;
    }
    if (d->feedback_map || s->feedback_map) {
        // DirectX-Specs "Sampler Feedback": feedback maps transcode
        // only through the ENCODE / DECODE modes.
        record_error(list, E_INVALIDARG, name, "a feedback map outside ENCODE / DECODE");
        return;
    }
    if (mode != D3D12_RESOLVE_MODE_AVERAGE) {
        // The backend resolves by averaging (MIN / MAX need
        // ProgrammableSamplePositions-era hardware support the caps pass
        // does not report; DECOMPRESS and sampler feedback likewise).
        unimplemented("ID3D12GraphicsCommandList1::ResolveSubresourceRegion",
                      "a MIN / MAX / DECOMPRESS / sampler feedback resolve");
        record_error(list, E_INVALIDARG, name, "resolve mode");
        return;
    }
    if (s->desc.sample_count <= 1 || d->desc.sample_count != 1) {
        record_error(list, E_INVALIDARG, name, "invalid resolve");
        return;
    }
    cmd::ResolveSubresource resolve{d->address, dst_serial, m.arg32(2),
                                    s->address, src_serial, m.arg32(6),
                                    m.arg32(8)};
    resolve.dst_x = m.arg32(3);
    resolve.dst_y = m.arg32(4);
    if (const GuestAddr rect = m.arg_ptr(7); rect != 0) {
        resolve.has_rect = true;
        for (u32 i = 0; i < 4; ++i) {
            resolve.rect[i] = static_cast<i32>(read_u32(rect + i * 4u));
        }
    }
    rec.commands.emplace_back(resolve);
    return;
}

void Frontend::record_write_buffer_immediate(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    // WriteBufferImmediate(UINT Count,
    //     const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *pParams,
    //     const D3D12_WRITEBUFFERIMMEDIATE_MODE *pModes). Every mode is
    //     honoured by the one in-order backend stream: MARKER_IN /
    //     MARKER_OUT only relax when the write may land.
    const u32 count = m.arg32(1);
    const GuestAddr params = m.arg_ptr(2);
    const GuestAddr modes = m.arg_ptr(3);
    if (count != 0 && params == 0) {
        record_error(list, E_INVALIDARG, name, "null parameters");
        return;
    }
    const auto& l = layout::D3D12_WRITEBUFFERIMMEDIATE_PARAMETER[m_is_64bit];
    cmd::WriteImmediate write{};
    for (u32 index = 0; index < count; ++index) {
        const GuestAddr at = params + index * l.size;
        const u64 va = read_u64(at + l.Dest);
        const u32 mode = modes != 0 ? read_u32(modes + index * 4u) : 0u;
        ::vitreo::graphics::BackendBuffer* target = nullptr;
        u64 offset = 0;
        // Learn asks for a 4-byte aligned Dest, but the runtime does not
        // check it (measured, a07 write_immediate "VA+2": S_OK); the
        // value is written at the address given.
        if (mode > D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT ||
            !resolve_va(va, 4, target, offset)) {
            record_error(list, E_INVALIDARG, name, "invalid destination");
            return;
        }
        write.writes.emplace_back(va, read_u32(at + l.Value));
    }
    if (!write.writes.empty()) rec.commands.emplace_back(std::move(write));
    return;
}

void Frontend::record_end_render_pass(CommandListRecordState& st) {
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    const bool compute = st.compute;
    const bool copy = st.copy;
    if (!st.require(!bundle && !compute && !copy)) return;
    if (!list.in_render_pass) {
        record_error(list, E_FAIL, name, "no render pass begun");
        return;
    }
    // Learn: a suspending pass may be resumed, including a pass that is
    // both. The ending resolve still runs (identical ending access on
    // every segment). The local copy is the surfaces' contents, taken
    // at replay after the draws in this segment.
    if (list.render_pass_suspending) {
        rec.commands.emplace_back(cmd::RenderPassSuspend{
            list.render_pass_surfaces, list.render_pass_allow_uav});
        list.render_pass_suspend_open = true;
        list.render_pass_suspend_surfaces = list.render_pass_surfaces;
        list.render_pass_suspend_uav = list.render_pass_allow_uav;
    } else {
        list.render_pass_suspend_open = false;
    }
    list.in_render_pass = false;
    list.render_pass_suspending = false;
    list.render_pass_surfaces.clear();
    for (auto& resolve : list.render_pass_resolves) {
        rec.commands.emplace_back(resolve);
    }
    list.render_pass_resolves.clear();
    return;
}

void Frontend::record_dispatch_rays(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool copy = st.copy;
    // DispatchRays(const D3D12_DISPATCH_RAYS_DESC *).
    if (!st.require(!copy)) return;
    const GuestAddr d = m.arg_ptr(1);
    if (d == 0) {
        record_error(list, E_INVALIDARG, name, "null description");
        return;
    }
    const auto& l = layout::D3D12_DISPATCH_RAYS_DESC[m_is_64bit];
    cmd::DispatchRays c{};
    c.raygen = read_u64(d + l.RayGenerationShaderRecord_StartAddress);
    c.raygen_size = read_u64(d + l.RayGenerationShaderRecord_SizeInBytes);
    c.miss = read_u64(d + l.MissShaderTable_StartAddress);
    c.miss_size = read_u64(d + l.MissShaderTable_SizeInBytes);
    c.miss_stride = read_u64(d + l.MissShaderTable_StrideInBytes);
    c.hit = read_u64(d + l.HitGroupTable_StartAddress);
    c.hit_size = read_u64(d + l.HitGroupTable_SizeInBytes);
    c.hit_stride = read_u64(d + l.HitGroupTable_StrideInBytes);
    c.callable = read_u64(d + l.CallableShaderTable_StartAddress);
    c.callable_size = read_u64(d + l.CallableShaderTable_SizeInBytes);
    c.callable_stride = read_u64(d + l.CallableShaderTable_StrideInBytes);
    c.width = read_u32(d + l.Width);
    c.height = read_u32(d + l.Height);
    c.depth = read_u32(d + l.Depth);
    // Raytracing.md: tables D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT
    // (64) aligned, strides 32-byte aligned and at most 4096. The runtime
    // does not refuse a table start off that alignment (measured,
    // d3d12_a48 local "stride0": a hit-group table at a record 96 bytes
    // into its buffer, Close S_OK and the rays run on the RTX 4080).
    for (const u64 stride : {c.miss_stride, c.hit_stride, c.callable_stride}) {
        if (stride % 32 != 0 || stride > 4096) {
            record_error(list, E_INVALIDARG, name, "a shader record stride");
            return;
        }
    }
    rec.commands.emplace_back(c);
    return;
}

void Frontend::record_enhanced_barrier(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    const bool bundle = st.bundle;
    // Barrier(UINT32 NumBarrierGroups, const D3D12_BARRIER_GROUP *).
    // The runtime's checks are d3d12_barrier.cpp's (DirectX-Specs
    // "Enhanced Barriers" and a07 enhanced_rules); ordering is the
    // StageOrder, as for ResourceBarrier. Measured: a
    // bundle fails Close with E_FAIL; zero groups, or a group of zero
    // barriers, are no-ops.
    if (!st.require(!bundle)) return;
    const u32 groups = m.arg32(1);
    const GuestAddr at = m.arg_ptr(2);
    if (groups != 0 && at == 0) {
        record_error(list, E_INVALIDARG, name, "null barrier group array");
        return;
    }
    const auto& gl = layout::D3D12_BARRIER_GROUP[m_is_64bit];
    const auto& glob = layout::D3D12_GLOBAL_BARRIER[m_is_64bit];
    const auto& tex = layout::D3D12_TEXTURE_BARRIER[m_is_64bit];
    const auto& buf = layout::D3D12_BUFFER_BARRIER[m_is_64bit];
    bool any = false;
    bool attachments = false;
    // Texture barriers that end attachment writes name their texture
    // (attachment_transition); a global one, or an unknown or reserved
    // resource, keeps the unconditional boundary.
    bool full_attachment_scope = false;
    StageOrder order;
    std::vector<std::weak_ptr<::vitreo::graphics::BackendTexture2D>> attachment_textures;
    for (u32 g = 0; g < groups; ++g) {
        const GuestAddr group = at + static_cast<u64>(g) * gl.size;
        const u32 type = read_u32(group + gl.Type);
        const u32 count = read_u32(group + gl.NumBarriers);
        GuestAddr barriers = 0;
        (void)read_pointer(group + gl.pGlobalBarriers, barriers);
        if (type > D3D12_BARRIER_TYPE_BUFFER) {
            record_error(list, E_INVALIDARG, name, "invalid barrier type");
            return;
        }
        if (count == 0) continue;
        if (barriers == 0) {
            record_error(list, E_INVALIDARG, name, "null barrier array");
            return;
        }
        const u32 stride = type == D3D12_BARRIER_TYPE_GLOBAL    ? glob.size
                           : type == D3D12_BARRIER_TYPE_TEXTURE ? tex.size
                                                                : buf.size;
        for (u32 i = 0; i < count; ++i) {
            const GuestAddr b = barriers + static_cast<u64>(i) * stride;
            // The four sync / access words lead every barrier kind.
            EnhancedBarrier e;
            e.sync_before = read_u32(b + glob.SyncBefore);
            e.sync_after = read_u32(b + glob.SyncAfter);
            e.access_before = read_u32(b + glob.AccessBefore);
            e.access_after = read_u32(b + glob.AccessAfter);
            const char* why = nullptr;
            const Resource* named = nullptr;
            if (type == D3D12_BARRIER_TYPE_GLOBAL) {
                why = barrier_sync_access_violation(e, list.type);
            } else if (type == D3D12_BARRIER_TYPE_TEXTURE) {
                GuestAddr address = 0;
                (void)read_pointer(b + tex.pResource, address);
                e.layout_before = read_u32(b + tex.LayoutBefore);
                e.layout_after = read_u32(b + tex.LayoutAfter);
                e.index_or_first_mip =
                    read_u32(b + tex.Subresources_IndexOrFirstMipLevel);
                e.num_mips = read_u32(b + tex.Subresources_NumMipLevels);
                e.first_slice = read_u32(b + tex.Subresources_FirstArraySlice);
                e.num_slices = read_u32(b + tex.Subresources_NumArraySlices);
                e.first_plane = read_u32(b + tex.Subresources_FirstPlane);
                e.num_planes = read_u32(b + tex.Subresources_NumPlanes);
                e.flags = read_u32(b + tex.Flags);
                named = find<Resource>(address, Kind::Resource);
                why = texture_barrier_violation(e, named, list.type);
            } else {
                GuestAddr address = 0;
                (void)read_pointer(b + buf.pResource, address);
                e.offset = read_u64(b + buf.Offset);
                e.size = read_u64(b + buf.Size);
                why = buffer_barrier_violation(
                    e, find<Resource>(address, Kind::Resource), list.type);
            }
            if (why != nullptr) {
                record_error(list, E_INVALIDARG, name, why);
                return;
            }
            // As ResourceBarrier's transition out of RENDER_TARGET /
            // DEPTH_WRITE: what was rendered must reach the texture
            // before a read the backend cannot see (a heap window's).
            // A texture barrier's access change applies to its own
            // subresources (DirectX-Specs, Enhanced Barriers); its sync
            // scope orders the other resources, which the ordering
            // barrier below does. So it is scoped to its texture, as a
            // legacy transition, when the backend scopes transitions
            // (cmd::Barrier::enhanced).
            // An attachable texture leaving UNORDERED_ACCESS ends a discard
            // made in that layout (compute lists), as in ResourceBarrier.
            const bool attachable_uav =
                type == D3D12_BARRIER_TYPE_TEXTURE && named != nullptr && named->texture &&
                (named->desc.flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                      D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0 &&
                (e.access_before & D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) != 0 &&
                e.layout_after != e.layout_before && e.sync_after != D3D12_BARRIER_SYNC_SPLIT;
            if (ends_attachment_writes(e, type) || attachable_uav) {
                attachments = true;
                if (type == D3D12_BARRIER_TYPE_TEXTURE && named != nullptr &&
                    (named->committed || named->placed) && !named->reserved &&
                    named->texture)
                    attachment_textures.emplace_back(named->texture);
                else
                    full_attachment_scope = true;
            }
            // DirectX-Specs, "Split barriers": the resource is not accessed
            // between the halves; the second one (SyncBefore SPLIT, every
            // stage) orders for both.
            if (e.sync_after != D3D12_BARRIER_SYNC_SPLIT) {
                order.add(stages_of_sync(e.sync_before), stages_of_sync(e.sync_after));
            }
            any = true;
        }
    }
    if (full_attachment_scope) attachment_textures.clear();
    if (any)
        rec.commands.emplace_back(cmd::Barrier{
            true, attachments,
            rec.barrier_textures.append(attachment_textures.begin(),
                                        attachment_textures.size()),
            false, {}, true, order, order});
    // DirectX-Specs, Enhanced Barriers: an ExecuteCommandLists boundary is a
    // full barrier to a caller of these, whose first scopes may be NONE.
    m_submissions_order_all.store(true, std::memory_order_relaxed);
    return;
}

void Frontend::record_set_blend_factor(CommandListRecordState& st) {
    Marshaler& m = st.m;
    Recording& rec = st.rec;
    if (!st.require(!st.compute && !st.copy)) return;
    // Learn: a null pointer means {1, 1, 1, 1}.
    const GuestAddr at = m.arg_ptr(1);
    cmd::SetBlendFactor factor{{1.0f, 1.0f, 1.0f, 1.0f}};
    if (at != 0) {
        for (u32 c = 0; c < 4; ++c) factor.factor[c] = read_f32(at + c * 4);
    }
    rec.commands.emplace_back(factor);
    return;
}

void Frontend::record_set_pipeline_state(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    if (!st.require(!st.copy)) return;
    PipelineState* pso = find<PipelineState>(m.arg_ptr(1),
                                             Kind::PipelineState);
    if (pso == nullptr) {
        record_error(list, E_INVALIDARG, name, "not a pipeline state");
        return;
    }
    // A list that binds a pipeline is about to need its Metal compile: move
    // it ahead of the pool's backlog so the replay seldom builds it itself.
    note_pipeline_use(rec, *pso);
    rec.commands.emplace_back(
        cmd::SetPipelineState{pso->address, pso->serial});
    return;
}

void Frontend::record_set_root_table(CommandListRecordState& st) {
    using S = GraphicsCommandListSlot;
    Marshaler& m = st.m;
    Recording& rec = st.rec;
    const usize slot = st.slot;
    // (UINT RootParameterIndex, D3D12_GPU_DESCRIPTOR_HANDLE by value --
    // two stack slots on x86).
    const bool is_compute = slot == S::SetComputeRootDescriptorTable;
    if (!st.require(!st.copy && (is_compute || !st.compute))) return;
    usize next = 0;
    const u64 handle = read_arg_u64(m, m_is_64bit, 2, next);
    rec.commands.emplace_back(
        cmd::SetRootTable{is_compute, m.arg32(1), handle});
    return;
}

void Frontend::record_set_root_constant(CommandListRecordState& st) {
    using S = GraphicsCommandListSlot;
    Marshaler& m = st.m;
    Recording& rec = st.rec;
    const usize slot = st.slot;
    // (UINT RootParameterIndex, UINT SrcData, UINT DestOffsetIn32BitValues)
    const bool is_compute = slot == S::SetComputeRoot32BitConstant;
    if (!st.require(!st.copy && (is_compute || !st.compute))) return;
    u32* const value = rec.root_constants.allocate(1);
    *value = m.arg32(2);
    rec.commands.emplace_back(cmd::SetRootConstants{
        is_compute, m.arg32(1), m.arg32(3), std::span<const u32>(value, 1)});
    return;
}

void Frontend::record_set_pipeline_state1(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    // SetPipelineState1(ID3D12StateObject *): graphics and compute
    // lists and bundles; a RAYTRACING_PIPELINE only (Raytracing.md).
    if (!st.require(!st.copy)) return;
    StateObject* so = find<StateObject>(m.arg_ptr(1), Kind::StateObject);
    if (so == nullptr || so->type != 3) {
        record_error(list, E_INVALIDARG, name, "not a raytracing pipeline state object");
        return;
    }
    rec.commands.emplace_back(cmd::SetPipelineState1{so->address, so->serial});
    return;
}

void Frontend::record_set_shading_rate(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    const char* name = st.name;
    // (D3D12_SHADING_RATE, const D3D12_SHADING_RATE_COMBINER[2]):
    // VariableShadingRateTier NOT_SUPPORTED (d3d12_caps.cpp says why);
    // 1x1 with no combiners or two PASSTHROUGH ones is the default
    // state and changes nothing.
    if (!st.require(!st.compute && !st.copy)) return;
    if (m.arg32(1) == D3D12_SHADING_RATE_1X1) {
        const GuestAddr combiners = m.arg_ptr(2);
        if (combiners == 0 ||
            (read_u32(combiners) == D3D12_SHADING_RATE_COMBINER_PASSTHROUGH &&
             read_u32(combiners + 4) == D3D12_SHADING_RATE_COMBINER_PASSTHROUGH)) {
            return;
        }
    }
    unimplemented("ID3D12GraphicsCommandList5::RSSetShadingRate",
                  "variable-rate shading (tier NOT_SUPPORTED)");
    record_error(list, E_INVALIDARG, name, "variable-rate shading");
    return;
}

void Frontend::record_set_front_and_back_stencil_ref(CommandListRecordState& st) {
    Marshaler& m = st.m;
    CommandList& list = st.list;
    Recording& rec = st.rec;
    const char* name = st.name;
    // D3D12_OPTIONS14 IndependentFrontAndBackStencilRefMaskSupported is
    // FALSE; one reference for both faces is what OMSetStencilRef sets.
    if (!st.require(!st.compute && !st.copy)) return;
    if (m.arg32(1) == m.arg32(2)) {
        rec.commands.emplace_back(cmd::SetStencilRef{m.arg32(1), m.arg32(1)});
        return;
    }
    unimplemented("ID3D12GraphicsCommandList8::OMSetFrontAndBackStencilRef",
                  "independent front / back stencil references");
    record_error(list, E_INVALIDARG, name, "independent stencil references");
    return;
}

void Frontend::command_list_method(Marshaler& m, CommandList& list,
                                   usize slot) {
    using S = GraphicsCommandListSlot;
    const char* name = slot < GRAPHICS_COMMAND_LIST_METHOD_COUNT
                           ? GRAPHICS_COMMAND_LIST_METHOD_NAMES[slot]
                           : "<slot>";
    switch (slot) {
    case S::GetType:
        m.set_return(list.type);
        return;
    case S::Close:
        command_list_close(m, list, name);
        return;
    case S::Reset:
        command_list_reset(m, list);
        return;
    default:
        break;
    }

    m.set_return(0);
    if (list.closed) {
        // A recording method on a closed list records nothing; the runtime
        // drops it (the debug layer is what reports it).
        d3d12_diag("ID3D12GraphicsCommandList::%s on a closed list", name);
        return;
    }
    // Learn (Command list types): copy lists take copies, barriers and
    // timestamps; compute lists no rasterizer or output-merger work.
    CommandListRecordState st{*this,
                              m,
                              list,
                              *list.recording,
                              slot,
                              name,
                              list.type == D3D12_COMMAND_LIST_TYPE_BUNDLE,
                              list.type == D3D12_COMMAND_LIST_TYPE_COMPUTE,
                              list.type == D3D12_COMMAND_LIST_TYPE_COPY,
                              m_is_64bit ? 8u : 4u};
    Recording& rec = st.rec;
    // Learn (Close): E_FAIL when an invalid API was called during recording.
    // DirectX-Specs "Render Passes" lists the calls the runtime removes the
    // list for. BeginRenderPass's own nesting check keeps its message.
    if (list.in_render_pass && forbidden_during_render_pass(slot)) {
        record_error(list, E_FAIL, name, "not allowed during a render pass");
        return;
    }

    switch (slot) {
    case S::ClearState:
        record_clear_state(st);
        return;
    case S::DrawInstanced:
        if (!st.require(!st.compute && !st.copy)) return;
        rec.commands.emplace_back(
            cmd::Draw{m.arg32(1), m.arg32(2), m.arg32(3), m.arg32(4)});
        return;
    case S::DrawIndexedInstanced:
        if (!st.require(!st.compute && !st.copy)) return;
        rec.commands.emplace_back(cmd::DrawIndexed{
            m.arg32(1), m.arg32(2), m.arg32(3),
            static_cast<i32>(m.arg32(4)), m.arg32(5)});
        return;
    case S::Dispatch:
        if (!st.require(!st.copy)) return;
        rec.commands.emplace_back(
            cmd::Dispatch{m.arg32(1), m.arg32(2), m.arg32(3)});
        rec.has_dispatch = true;
        return;
    case S::CopyBufferRegion:
        record_copy_buffer_region(st);
        return;
    case S::CopyTextureRegion:
        record_copy_texture_region(st);
        return;
    case S::CopyResource:
        record_copy_resource(st);
        return;
    case S::ResolveSubresource:
        record_resolve_subresource(st);
        return;
    case S::IASetPrimitiveTopology:
        if (!st.require(!st.compute && !st.copy)) return;
        rec.commands.emplace_back(cmd::SetTopology{m.arg32(1)});
        return;
    case S::RSSetViewports:
        record_set_viewports(st);
        return;
    case S::RSSetScissorRects:
        record_set_scissor_rects(st);
        return;
    case S::OMSetBlendFactor:
        record_set_blend_factor(st);
        return;
    case S::OMSetStencilRef:
        if (!st.require(!st.compute && !st.copy)) return;
        rec.commands.emplace_back(cmd::SetStencilRef{m.arg32(1), m.arg32(1)});
        return;
    case S::SetPipelineState:
        record_set_pipeline_state(st);
        return;
    case S::ResourceBarrier:
        record_resource_barrier(st);
        return;
    case S::ExecuteBundle:
        record_execute_bundle(st);
        return;
    case S::SetDescriptorHeaps:
        record_set_descriptor_heaps(st);
        return;
    case S::SetComputeRootSignature:
    case S::SetGraphicsRootSignature:
        record_set_root_signature(st);
        return;
    case S::SetComputeRootDescriptorTable:
    case S::SetGraphicsRootDescriptorTable:
        record_set_root_table(st);
        return;
    case S::SetComputeRoot32BitConstant:
    case S::SetGraphicsRoot32BitConstant:
        record_set_root_constant(st);
        return;
    case S::SetComputeRoot32BitConstants:
    case S::SetGraphicsRoot32BitConstants:
        record_set_root_constants(st);
        return;
    case S::SetComputeRootConstantBufferView:
    case S::SetGraphicsRootConstantBufferView:
    case S::SetComputeRootShaderResourceView:
    case S::SetGraphicsRootShaderResourceView:
    case S::SetComputeRootUnorderedAccessView:
    case S::SetGraphicsRootUnorderedAccessView:
        record_set_root_view(st);
        return;
    case S::IASetIndexBuffer:
        record_set_index_buffer(st);
        return;
    case S::IASetVertexBuffers:
        record_set_vertex_buffers(st);
        return;
    case S::SOSetTargets:
        record_so_set_targets(st);
        return;
    case S::OMSetRenderTargets:
        record_set_render_targets(st);
        return;
    case S::ClearDepthStencilView:
        record_clear_depth_stencil_view(st);
        return;
    case S::ClearRenderTargetView:
        record_clear_render_target_view(st);
        return;
    case S::ClearUnorderedAccessViewUint:
    case S::ClearUnorderedAccessViewFloat:
        record_clear_unordered_access_view(st);
        return;
    case S::DiscardResource:
        record_discard_resource(st);
        return;
    case S::SetMarker:
    case S::BeginEvent:
        record_event(st);
        return;
    case S::EndEvent:
        rec.commands.emplace_back(cmd::Event{2u, std::string()});
        return;
    case S::SetPredication:
        record_set_predication(st);
        return;
    case S::BeginQuery:
    case S::EndQuery:
        record_query(st);
        return;
    case S::ResolveQueryData:
        record_resolve_query_data(st);
        return;
    case S::ExecuteIndirect:
        record_execute_indirect(st);
        return;
    case S::CopyTiles:
        record_copy_tiles(st);
        return;
    case S::AtomicCopyBufferUINT:
    case S::AtomicCopyBufferUINT64:
        record_atomic_copy_buffer(st);
        return;
    case S::OMSetDepthBounds:
        // (FLOAT Min, FLOAT Max). DepthBoundsTestSupported is FALSE, so no
        // pipeline tests against them; they are state all the same.
        if (!st.require(!st.compute && !st.copy)) return;
        rec.commands.emplace_back(cmd::SetDepthBounds{m.arg_f32(1), m.arg_f32(2)});
        return;
    case S::SetSamplePositions:
        // (UINT NumSamplesPerPixel, UINT NumPixels, D3D12_SAMPLE_POSITION *).
        // ProgrammableSamplePositionsTier NOT_SUPPORTED: only the reset to
        // the standard pattern (0 samples or no positions) is valid.
        if (!st.require(!st.compute && !st.copy)) return;
        if (m.arg32(1) == 0 || m.arg_ptr(3) == 0) return;
        unimplemented("ID3D12GraphicsCommandList1::SetSamplePositions",
                      "programmable sample positions (tier NOT_SUPPORTED)");
        record_error(list, E_INVALIDARG, name, "programmable sample positions");
        return;
    case S::ResolveSubresourceRegion:
        record_resolve_subresource_region(st);
        return;
    case S::WriteBufferImmediate:
        record_write_buffer_immediate(st);
        return;
    case S::BeginRenderPass:
        begin_render_pass(m, list, name);
        return;
    case S::EndRenderPass:
        record_end_render_pass(st);
        return;
    case S::InitializeMetaCommand:
    case S::ExecuteMetaCommand:
        // No meta command exists (EnumerateMetaCommands reports none).
        record_error(list, E_INVALIDARG, name, "not a meta command");
        return;
    case S::BuildRaytracingAccelerationStructure:
    case S::EmitRaytracingAccelerationStructurePostbuildInfo:
    case S::CopyRaytracingAccelerationStructure:
        // Graphics and compute lists, not bundles (Raytracing.md).
        if (!st.require(!st.bundle && !st.copy)) return;
        (void)record_raytracing(m, list, slot, name);
        return;
    case S::SetPipelineState1:
        record_set_pipeline_state1(st);
        return;
    case S::DispatchRays:
        record_dispatch_rays(st);
        return;
    case S::RSSetShadingRate:
        record_set_shading_rate(st);
        return;
    case S::RSSetShadingRateImage:
        if (!st.require(!st.compute && !st.copy)) return;
        if (m.arg_ptr(1) == 0) return;
        unimplemented("ID3D12GraphicsCommandList5::RSSetShadingRateImage",
                      "variable-rate shading (tier NOT_SUPPORTED)");
        record_error(list, E_INVALIDARG, name, "variable-rate shading");
        return;
    case S::DispatchMesh:
        // (UINT ThreadGroupCountX, Y, Z): a graphics command; the bound
        // pipeline's mesh (or amplification) shader runs at draw time.
        if (!st.require(!st.compute && !st.copy)) return;
        rec.commands.emplace_back(
            cmd::DispatchMesh{m.arg32(1), m.arg32(2), m.arg32(3)});
        return;
    case S::Barrier:
        record_enhanced_barrier(st);
        return;
    case S::OMSetFrontAndBackStencilRef:
        record_set_front_and_back_stencil_ref(st);
        return;
    case S::RSSetDepthBias:
        // D3D12_OPTIONS16 DynamicDepthBiasSupported is FALSE.
        unimplemented("ID3D12GraphicsCommandList9::RSSetDepthBias",
                      "dynamic depth bias (not supported)");
        record_error(list, E_INVALIDARG, name, "dynamic depth bias");
        return;
    case S::IASetIndexBufferStripCutValue:
        // D3D12_OPTIONS15 DynamicIndexBufferStripCutSupported is FALSE.
        unimplemented("ID3D12GraphicsCommandList9::IASetIndexBufferStripCutValue",
                      "dynamic strip-cut values (not supported)");
        record_error(list, E_INVALIDARG, name, "dynamic strip cut");
        return;
    case S::SetProgram:
    case S::DispatchGraph:
        unimplemented((std::string("ID3D12GraphicsCommandList10::") + name).c_str(),
                      "work graphs / generic programs (not supported)");
        record_error(list, E_INVALIDARG, name, "work graphs");
        return;
    case S::SetProtectedResourceSession:
        // A null session is the default.
        if (m.arg_ptr(1) == 0) return;
        break;
    case S::SetViewInstanceMask:
        // DirectX-Specs "View Instancing": bit i enables view instance i;
        // honoured only by pipelines with ENABLE_VIEW_INSTANCE_MASKING.
        if (!st.require(!st.compute && !st.copy)) return;
        rec.commands.emplace_back(cmd::SetViewInstanceMask{m.arg32(1)});
        return;
    default:
        break;
    }
    // Every slot has a case above; the IUnknown / ID3D12Object ones are
    // d3d12_objects.cpp's. A non-null protected session or a non-zero view
    // instance mask (features the caps pass reports unsupported) end here.
    std::string api = std::string("ID3D12GraphicsCommandList::") + name;
    unimplemented(api.c_str(), "not implemented");
    record_error(list, E_INVALIDARG, name, "not implemented");
}

// Parsed first, recorded after every target validates, so a failure
// leaves the list's command stream unchanged.
struct Frontend::RenderPassPlannedTarget {
    Descriptor desc{};
    bool bind{false};
    bool clear{false};
    std::array<float, 4> color{};
};

struct Frontend::RenderPassDepthPlan {
    bool clear_depth = false;
    u32 depth_clear_flags = 0;
    float depth_value = 0.0f;
    u8 stencil_value = 0;
};

bool Frontend::add_render_pass_resolves(
    std::vector<cmd::ResolveSubresource>& resolves, GuestAddr src_ptr,
    GuestAddr dst_ptr, u32 subresources, GuestAddr params, u32 format,
    u32 mode) {
    const auto& sp = layout::D3D12_RENDER_PASS_ENDING_ACCESS_RESOLVE_SUBRESOURCE_PARAMETERS[m_is_64bit];
    // An ending RESOLVE: one whole-subresource average per parameter.
    GuestAddr src = 0;
    GuestAddr dst = 0;
    (void)read_pointer(src_ptr, src);
    (void)read_pointer(dst_ptr, dst);
    Resource* s = find<Resource>(src, Kind::Resource);
    Resource* d = find<Resource>(dst, Kind::Resource);
    if (s == nullptr || d == nullptr || (subresources != 0 && params == 0)) {
        return false;
    }
    for (u32 index = 0; index < subresources; ++index) {
        const GuestAddr at = params + index * sp.size;
        const bool whole =
            read_u32(at + sp.DstX) == 0 && read_u32(at + sp.DstY) == 0 &&
            read_u32(at + sp.SrcRect_left) == 0 &&
            read_u32(at + sp.SrcRect_top) == 0;
        if (mode != D3D12_RESOLVE_MODE_AVERAGE || !whole ||
            s->desc.sample_count <= 1) {
            unimplemented("ID3D12GraphicsCommandList4::BeginRenderPass",
                          "a resolve ending other than a whole-"
                          "subresource average");
            return false;
        }
        resolves.push_back(cmd::ResolveSubresource{
            d->address, d->serial, read_u32(at + sp.DstSubresource),
            s->address, s->serial, read_u32(at + sp.SrcSubresource),
            format});
    }
    return true;
}

bool Frontend::plan_render_pass_targets(
    CommandList& list, const char* name, u32 count, GuestAddr targets,
    std::vector<cmd::ResolveSubresource>& resolves,
    std::vector<RenderPassPlannedTarget>& planned,
    std::vector<cmd::RenderPassSurface>& surfaces) {
    const auto& rt = layout::D3D12_RENDER_PASS_RENDER_TARGET_DESC[m_is_64bit];
    for (u32 index = 0; index < count; ++index) {
        const GuestAddr at = targets + index * rt.size;
        RenderPassPlannedTarget target{};
        GuestAddr handle = 0;
        (void)read_pointer(at + rt.cpuDescriptor_ptr, handle);
        if (!snapshot_cpu_descriptor(handle, DescriptorType::Rtv, target.desc)) {
            record_error(list, E_INVALIDARG, name, "not an RTV descriptor");
            return false;
        }
        const u32 begin_type = read_u32(at + rt.BeginningAccess_Type);
        const u32 end_type = read_u32(at + rt.EndingAccess_Type);
        if (begin_type > D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS ||
            end_type > D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS) {
            record_error(list, E_INVALIDARG, name, "invalid access type");
            return false;
        }
        // DirectX-Specs, "Surfaces That BeginRenderPass Binds For Raster":
        // DISCARD, PRESERVE and CLEAR are bound; NO_ACCESS is not, and the
        // bound list has no gaps.
        target.bind =
            begin_type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD ||
            begin_type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE ||
            begin_type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
        if (begin_type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
            target.clear = true;
            for (u32 c = 0; c < 4; ++c) {
                target.color[c] = read_f32(
                    at + rt.BeginningAccess_Clear_ClearValue_Color + c * 4);
            }
        }
        if (end_type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE &&
            !add_render_pass_resolves(
                          resolves,
                          at + rt.EndingAccess_Resolve_pSrcResource,
                          at + rt.EndingAccess_Resolve_pDstResource,
                          read_u32(at + rt.EndingAccess_Resolve_SubresourceCount),
                          [&] {
                              GuestAddr p = 0;
                              (void)read_pointer(
                                  at + rt.EndingAccess_Resolve_pSubresourceParameters,
                                  p);
                              return p;
                          }(),
                          read_u32(at + rt.EndingAccess_Resolve_Format),
                          read_u32(at + rt.EndingAccess_Resolve_ResolveMode))) {
            record_error(list, E_INVALIDARG, name, "invalid resolve ending");
            return false;
        }
        cmd::RenderPassSurface surface{};
        surface.resource = target.desc.resource;
        surface.serial = target.desc.resource_serial;
        surface.mip = target.desc.most_detailed_mip;
        surface.slice = target.desc.first_slice;
        surface.array_size = target.desc.array_size;
        surface.format = target.desc.format;
        surface.flags = target.desc.flags;
        surface.beginning = begin_type;
        surface.ending = end_type;
        if (target.clear) surface.clear = target.color;
        surfaces.push_back(surface);
        planned.push_back(std::move(target));
    }
    return true;
}

bool Frontend::plan_render_pass_depth(
    CommandList& list, const char* name, GuestAddr depth,
    cmd::SetRenderTargets& bind, RenderPassDepthPlan& plan,
    std::vector<cmd::RenderPassSurface>& surfaces) {
    const auto& ds = layout::D3D12_RENDER_PASS_DEPTH_STENCIL_DESC[m_is_64bit];
    GuestAddr handle = 0;
    (void)read_pointer(depth + ds.cpuDescriptor_ptr, handle);
    if (!snapshot_cpu_descriptor(handle, DescriptorType::Dsv, bind.dsv)) {
        record_error(list, E_INVALIDARG, name, "not a DSV descriptor");
        return false;
    }
    const u32 depth_begin = read_u32(depth + ds.DepthBeginningAccess_Type);
    const u32 stencil_begin =
        read_u32(depth + ds.StencilBeginningAccess_Type);
    const u32 depth_end = read_u32(depth + ds.DepthEndingAccess_Type);
    const u32 stencil_end = read_u32(depth + ds.StencilEndingAccess_Type);
    if (depth_begin > D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS ||
        stencil_begin > D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS ||
        depth_end > D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS ||
        stencil_end > D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS) {
        record_error(list, E_INVALIDARG, name, "invalid access type");
        return false;
    }
    const DepthStencilPlanes planes = depth_stencil_planes(bind.dsv.format);
    const auto plane_end_resolve = [](bool exists, u32 ending) {
        return exists &&
               ending == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE;
    };
    if (plane_end_resolve(planes.depth, depth_end) ||
        plane_end_resolve(planes.stencil, stencil_end)) {
        unimplemented("ID3D12GraphicsCommandList4::BeginRenderPass",
                      "depth / stencil resolve endings");
        record_error(list, E_INVALIDARG, name, "depth-stencil resolve");
        return false;
    }
    const auto accesses = [](bool exists, u32 beginning) {
        return exists &&
               beginning != D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
    };
    const auto ignores = [](bool exists, u32 beginning) {
        return exists &&
               beginning == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
    };
    // One DSV bind cannot hide a single plane. Depth-only views have no
    // stencil plane, so stencil NO_ACCESS there is not this case.
    if ((accesses(planes.depth, depth_begin) &&
         ignores(planes.stencil, stencil_begin)) ||
        (accesses(planes.stencil, stencil_begin) &&
         ignores(planes.depth, depth_begin))) {
        unimplemented("ID3D12GraphicsCommandList4::BeginRenderPass",
                      "depth and stencil accessed independently");
        record_error(list, E_FAIL, name,
                     "depth and stencil accessed independently");
        return false;
    }
    bind.has_dsv = accesses(planes.depth, depth_begin) ||
                   accesses(planes.stencil, stencil_begin);
    if (planes.depth &&
        depth_begin == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
        plan.depth_clear_flags |= D3D12_CLEAR_FLAG_DEPTH;
        plan.depth_value = read_f32(
            depth +
            ds.DepthBeginningAccess_Clear_ClearValue_DepthStencil_Depth);
    }
    if (planes.stencil &&
        stencil_begin == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
        plan.depth_clear_flags |= D3D12_CLEAR_FLAG_STENCIL;
        const auto stencil = m_memory.read_u8(
            depth +
            ds.StencilBeginningAccess_Clear_ClearValue_DepthStencil_Stencil);
        plan.stencil_value = stencil.is_ok() ? stencil.value() : 0;
    }
    plan.clear_depth = plan.depth_clear_flags != 0;
    cmd::RenderPassSurface surface{};
    surface.depth_stencil = true;
    surface.resource = bind.dsv.resource;
    surface.serial = bind.dsv.resource_serial;
    surface.mip = bind.dsv.most_detailed_mip;
    surface.slice = bind.dsv.first_slice;
    surface.array_size = bind.dsv.array_size;
    surface.format = bind.dsv.format;
    surface.flags = bind.dsv.flags;
    surface.beginning = depth_begin;
    surface.ending = depth_end;
    surface.stencil_beginning = stencil_begin;
    surface.stencil_ending = stencil_end;
    if ((plan.depth_clear_flags & D3D12_CLEAR_FLAG_DEPTH) != 0) {
        surface.clear[0] = plan.depth_value;
    }
    if ((plan.depth_clear_flags & D3D12_CLEAR_FLAG_STENCIL) != 0) {
        surface.stencil_clear = plan.stencil_value;
    }
    surfaces.push_back(surface);
    return true;
}

void Frontend::begin_render_pass(Marshaler& m, CommandList& list,
                                 const char* name) {
    // BeginRenderPass(UINT NumRenderTargets,
    //     const D3D12_RENDER_PASS_RENDER_TARGET_DESC *pRenderTargets,
    //     const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *pDepthStencil,
    //     D3D12_RENDER_PASS_FLAGS Flags).
    // D3D12_RENDER_PASS_TIER_0 (Learn, D3D12_RENDER_PASS_TIER; DirectX-Specs
    // "Render Passes"): the runtime records the pass as non-render-pass
    // commands. A CLEAR beginning is ClearRenderTargetView /
    // ClearDepthStencilView. Surfaces the spec binds for raster (CLEAR,
    // PRESERVE, and DISCARD) are one OMSetRenderTargets, with NO_ACCESS
    // left out and the list packed. DISCARD may keep the previous contents
    // (DirectX-Specs: "may return the previously-written contents, or it
    // may return uninitialized data"), which is what this stream records,
    // the same outcome as DiscardResource. A whole-subresource AVERAGE
    // RESOLVE is ResolveSubresource at EndRenderPass.
    // Learn (render passes, "Suspending-passes, and resuming-passes"): a
    // suspending pass may be resumed, the two name identical views and
    // access, and both lists run in one ExecuteCommandLists. The resume
    // does not repeat the beginning clear: replay puts the suspending
    // segment's local copy back first. A UAV write to those surfaces
    // between the two is overwritten by that copy (the documented hazard;
    // no GPU operation belongs in the gap). Tier stays 0: Learn assigns
    // tier 1 to a driver implementation and tier 2 to efficient UAV writes
    // inside a pass, which this emulation is not.
    if (list.type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        record_error(list, E_FAIL, name, "not callable on this list type");
        return;
    }
    if (list.in_render_pass) {
        record_error(list, E_FAIL, name, "a render pass is already begun");
        return;
    }
    const u32 count = m.arg32(1);
    const GuestAddr targets = m.arg_ptr(2);
    const GuestAddr depth = m.arg_ptr(3);
    const u32 flags = m.arg32(4);
    if (count > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
        (count != 0 && targets == 0) ||
        (flags & ~(D3D12_RENDER_PASS_FLAG_ALLOW_UAV_WRITES |
                   D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS |
                   D3D12_RENDER_PASS_FLAG_RESUMING_PASS)) != 0) {
        record_error(list, E_INVALIDARG, name, "invalid render pass");
        return;
    }
    // DirectX-Specs: either list is optional, and at least one is named.
    if (count == 0 && depth == 0) {
        record_error(list, E_INVALIDARG, name, "no render target or depth stencil");
        return;
    }
    Recording& rec = *list.recording;
    std::vector<cmd::ResolveSubresource> resolves;
    std::vector<RenderPassPlannedTarget> planned;
    planned.reserve(count);
    std::vector<cmd::RenderPassSurface> surfaces;
    surfaces.reserve(count + 1);
    if (!plan_render_pass_targets(list, name, count, targets, resolves,
                                  planned, surfaces)) {
        return;
    }
    cmd::SetRenderTargets bind{};
    RenderPassDepthPlan depth_plan{};
    if (depth != 0) {
        if (!plan_render_pass_depth(list, name, depth, bind, depth_plan,
                                    surfaces)) {
            return;
        }
    }
    const bool clear_depth = depth_plan.clear_depth;
    const u32 depth_clear_flags = depth_plan.depth_clear_flags;
    const float depth_value = depth_plan.depth_value;
    const u8 stencil_value = depth_plan.stencil_value;
    const bool resuming =
        (flags & D3D12_RENDER_PASS_FLAG_RESUMING_PASS) != 0;
    const bool suspending =
        (flags & D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS) != 0;
    const bool allow_uav =
        (flags & D3D12_RENDER_PASS_FLAG_ALLOW_UAV_WRITES) != 0;
    // A resume on this list can be checked now. A resume of another list's
    // suspend is checked when both execute, in that order.
    if (resuming && list.render_pass_suspend_open &&
        !cmd::same_render_pass(list.render_pass_suspend_surfaces,
                               list.render_pass_suspend_uav, surfaces,
                               allow_uav)) {
        record_error(list, E_FAIL, name,
                     "resuming pass does not match the suspended pass");
        return;
    }
    u32 clear_count = clear_depth ? 1u : 0u;
    for (const RenderPassPlannedTarget& target : planned) {
        if (target.clear) ++clear_count;
    }
    if (resuming) {
        rec.commands.emplace_back(
            cmd::RenderPassResume{surfaces, allow_uav, clear_count});
    }
    for (const RenderPassPlannedTarget& target : planned) {
        if (!target.clear) continue;
        cmd::ClearRenderTarget clear{};
        clear.rtv = target.desc;
        clear.color = target.color;
        rec.commands.emplace_back(std::move(clear));
    }
    if (clear_depth) {
        cmd::ClearDepthStencil clear{};
        clear.dsv = bind.dsv;
        clear.flags = depth_clear_flags;
        clear.depth = depth_value;
        clear.stencil = stencil_value;
        rec.commands.emplace_back(std::move(clear));
    }
    for (const RenderPassPlannedTarget& target : planned) {
        if (!target.bind) continue;
        bind.rtvs[bind.count] = target.desc;
        ++bind.count;
    }
    rec.commands.emplace_back(
        cmd::BindRenderTargets{rec.render_targets.append(&bind, 1).data()});
    list.in_render_pass = true;
    list.render_pass_suspending = suspending;
    list.render_pass_allow_uav = allow_uav;
    list.render_pass_surfaces = std::move(surfaces);
    list.render_pass_resolves = std::move(resolves);
}

void Frontend::replay_copy_tiles(const cmd::CopyTiles& command) {
    Resource* tiled =
        find_serial<Resource>(command.tiled, command.tiled_serial, Kind::Resource);
    Resource* linear = find_serial<Resource>(command.buffer, command.buffer_serial,
                                             Kind::Resource);
    if (tiled == nullptr || linear == nullptr || linear->buffer() == nullptr) {
        return;
    }
    bool refused = false;
    for (const cmd::CopyTile& tile : command.tiles) {
        const u64 at = linear->offset + tile.buffer_offset;
        bool ok = false;
        if (tile.texture) {
            ok = tiled->texture != nullptr &&
                 m_backend.copy_texture_buffer_region(
                     tiled->texture.get(), tile.level, tile.slice, tile.x, tile.y,
                     tile.width, tile.height, linear->buffer(), at, tile.row_pitch,
                     command.to_tiled);
        } else if (::vitreo::graphics::BackendBuffer* sparse = tiled->buffer()) {
            ok = command.to_tiled
                     ? m_backend.copy_buffer_region(sparse, tile.tiled_offset,
                                                    linear->buffer(), at, tile.bytes)
                     : m_backend.copy_buffer_region(linear->buffer(), at, sparse,
                                                    tile.tiled_offset, tile.bytes);
        }
        refused = refused || !ok;
    }
    if (refused) {
        unimplemented("ID3D12GraphicsCommandList::CopyTiles",
                      "tile the backend cannot copy");
    }
}

}  // namespace vitreo::winapi::d3d12
