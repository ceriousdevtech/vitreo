#pragma once
/// @file d3d12_internal.hpp
/// @brief The d3d12.dll implementation shared by its translation units: the
/// object model, every object's state, and the Frontend that owns them.
///
/// Nothing here is typed from memory. Vtable orders, stdcall byte counts, IIDs
/// and slot names come from d3d12_vtables.hpp; enum values, #defines and
/// HRESULTs from d3d12_constants.hpp; guest struct offsets (x86 and x64) from
/// d3d12_layouts.hpp. All three are generated from the SDK headers and checked
/// in CTest (tools/audit_d3d11_vtables.py, tools/gen_d3d12_layouts.py).
///
///   * memory: an ID3D12Heap is a BackendHeap; a placed or committed buffer is
///     a window (heap buffer, offset) of one, with a stable GPU VA; a
///     CPU-visible heap is mapped into the guest once, so Map is zero-copy.
///   * descriptors: host-side records in a descriptor heap; CPU handles are
///     addresses in a reserved, never-dereferenced guest range.
///   * command lists record a frontend command stream; ExecuteCommandLists
///     translates it into backend work, resolving root signatures and
///     descriptor tables THEN -- D3D12 lets an application rewrite a
///     descriptor after recording and before execution.

#include "winapi/graphics/common/d3d_sampler.hpp"
#include "winapi/graphics/d3d12/d3d12.hpp"
#include "winapi/graphics/d3d12/d3d12_caps.hpp"
#include "winapi/graphics/d3d12/d3d12_constants.hpp"
#include "winapi/graphics/d3d12/d3d12_drawn_pipelines.hpp"
#include "winapi/graphics/d3d12/d3d12_layouts.hpp"
#include "winapi/graphics/d3d12/d3d12_lock.hpp"
#include "winapi/graphics/d3d12/d3d12_raytracing.hpp"
#include "winapi/graphics/d3d12/d3d12_shader_cache_disk.hpp"
#include "winapi/graphics/d3d12/d3d12_vtables.hpp"
#include "winapi/common/guid_text.hpp"
#include "winapi/core/guest_com.hpp"
#include "winapi/core/marshaler.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/common/frame_profile.hpp"
#include "graphics/common/idle_cores.hpp"
#include "graphics/common/lent_priority.hpp"
#include "graphics/common/packed_bytes.hpp"
#include "graphics/shaders/dxbc_parser.hpp"
#include "graphics/shaders/mesh_stage.hpp"
#include "graphics/shaders/pipeline_stats.hpp"
#include "graphics/shaders/dxil_raytracing.hpp"
#include "platform/macos/metal_cache_upkeep.hpp"
#include "graphics/shaders/raster_emulation_types.hpp"
#include "graphics/shaders/sampler_feedback_layout.hpp"
#include "graphics/shaders/shader_types.hpp"
#include "core/base/graphics_shared_switches.hpp"

#include "vitreo/wait_trace.hpp"
#include <vitreo/hash.hpp>
#include <vitreo/com_iids.hpp>
#include <vitreo/common.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <span>
#include <thread>
#include <type_traits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo {
class GuestMemory;
}
namespace vitreo::winapi {
class HandleTable;
}

#include <atomic>

namespace vitreo::winapi::inline d3d12 {

/// Times command-list replay blocked the CPU on the GPU (a readback copy
/// and its wait). Tests read it to prove a path never waits.
inline std::atomic<u64> g_replay_cpu_waits{0};

// Stream-output limits the generated constants header does not emit.
// mingw-w64 13.0.0 include/d3d12.h:
//   D3D12_SO_NO_RASTERIZED_STREAM (0xffffffff)
//   D3D12_SO_STREAM_COUNT (4)
//   D3D12_SO_OUTPUT_COMPONENT_COUNT (128)
//   D3D12_SO_BUFFER_MAX_STRIDE_IN_BYTES (2048)
// D3D12_SO_BUFFER_SLOT_COUNT is already in d3d12_constants.hpp.
inline constexpr u32 D3D12_SO_NO_RASTERIZED_STREAM = 0xffffffffu;
inline constexpr u32 D3D12_SO_STREAM_COUNT = 4u;
inline constexpr u32 D3D12_SO_OUTPUT_COMPONENT_COUNT = 128u;
inline constexpr u32 D3D12_SO_BUFFER_MAX_STRIDE_IN_BYTES = 2048u;

// =============================================================================
// Diagnostics
// =============================================================================

/// VITREO_D3D12_DIAG: log device creation, capability queries and every
/// failure path a guest reaches. Diagnostic only.
[[nodiscard]] inline bool diag_enabled() {
    static const bool enabled = switches::graphics_shared::d3d12_diag.enabled();
    return enabled;
}

/// VITREO_D3D12_DUMP_REFUSED=<dir>: every refused pipeline creation writes
/// its description, shader blobs and refusal reason into <dir>
/// (PipelineRefusalScope). Diagnostic only; nullptr when unset.
[[nodiscard]] const char* refused_pipeline_dump_dir();
/// VITREO_D3D12_DUMP_PSOS=<dir>: every pipeline creation that succeeds
/// writes the same dump into <dir>, with every guest range the creation read
/// (`.mem.bin`), for tests/tools/d3d12_pso_replay.cpp. Without the variable,
/// the marker file /tmp/vitreo-d3d12-dump-psos turns it on (its first line
/// the directory; empty: /tmp/vitreo-d3d12-psos). Diagnostic only; nullptr
/// when off.
[[nodiscard]] const char* created_pipeline_dump_dir();

/// True while a pipeline creation runs on this thread (PipelineRefusalScope):
/// every d3d12_diag and unimplemented line is then also kept as a reason the
/// pipeline may be refused for.
[[nodiscard]] bool pipeline_refusal_recording();
/// Keep @p text as one reason of the pipeline creation on this thread.
void note_pipeline_refusal(const char* text);

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
inline void d3d12_diag(const char* format, ...) {
    const bool record = pipeline_refusal_recording();
    if (!diag_enabled() && !record) return;
    char buffer[768];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (record) note_pipeline_refusal(buffer);
    if (diag_enabled()) std::fprintf(stderr, "[d3d12-diag] %s\n", buffer);
}

/// A recorded command the replay drops or cuts short: d3d12_diag, and each
/// distinct reason is logged once without VITREO_D3D12_DIAG. A dropped draw
/// is otherwise only something missing from the picture.
void d3d12_dropped(const char* format, ...) __attribute__((format(printf, 1, 2)));

/// A refused pipeline-creation step that is D3D12 validation (the documented
/// or measured failure of the description): its reason, @p format, is logged
/// under VITREO_D3D12_DIAG and kept for the refusal report. Returns @p hr.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
u32 refuse(u32 hr, const char* format, ...);

/// The one-time `[vitreo] UNIMPLEMENTED d3d12!<api>: <case>` line every
/// unimplementable case prints where it is called. Once per distinct
/// (api, case) text.
void unimplemented(const char* api, const char* what);
/// Raised whenever a CommandList or Device object is destroyed (any
/// frontend): a pointer to one, cached and read under the frontend lock, is
/// live while this has not moved since it was cached (destruction needs the
/// exclusive lock, which no recording or shared hold overlaps).
[[nodiscard]] u64 fast_entry_generation() noexcept;

// =============================================================================
// Small shared helpers
// =============================================================================

/// FNV-1a, 64-bit: blob identity (root signatures, cached pipelines).
[[nodiscard]] inline u64 fnv1a(const void* data, usize size,
                               u64 hash = kFnv1a64OffsetBasis) {
    return fnv1a64_bytes(data, size, hash);
}

/// WKPDID_D3DDebugObjectNameW {4cca5fd8-921f-42c8-8566-70caf2a9b741}: the
/// private-data GUID ID3D12Object::SetName stores under (Learn, SetName).
inline constexpr Guid WKPDID_D3DDEBUGOBJECTNAMEW{
    0x4CCA5FD8, 0x921F, 0x42C8, {0x85, 0x66, 0x70, 0xCA, 0xF2, 0xA9, 0xB7, 0x41}};

/// WKPDID_D3D12UniqueObjectId {1b39de15-ec04-4bae-ba4d-8cef79fc04c1}
/// (Windows SDK 10.0.26100.0 um/d3dcommon.h; not in mingw-w64): a read-only
/// 8-byte id the runtime gives every object (measured, a01 privdata: size 8).
inline constexpr Guid WKPDID_D3D12UNIQUEOBJECTID{
    0x1B39DE15, 0xEC04, 0x4BAE, {0xBA, 0x4D, 0x8C, 0xEF, 0x79, 0xFC, 0x04, 0xC1}};

/// TIMESTAMP query ticks per second: GPU completion times are host-clock
/// nanoseconds (graphics::GpuTimestamp::gpu_time_ns), as D3D11's are.
inline constexpr u64 TIMESTAMP_FREQUENCY_HZ = 1000000000ull;
/// The host clock GPU completion times are in (mach_absolute_time, in ns):
/// GetClockCalibration's GPU half.
[[nodiscard]] u64 host_gpu_clock_ns();

/// Read a `UINT64` (or an 8-byte struct such as D3D12_GPU_DESCRIPTOR_HANDLE)
/// passed by value: one argument slot on x64, two on x86. @p next_index is
/// where the following parameter starts.
[[nodiscard]] inline u64 read_arg_u64(const Marshaler& m, bool is_64bit,
                                      usize index, usize& next_index) {
    if (is_64bit) {
        next_index = index + 1;
        return m.arg(index);
    }
    next_index = index + 2;
    return static_cast<u64>(m.arg32(index)) |
           (static_cast<u64>(m.arg32(index + 1)) << 32);
}

/// Index of the interface table whose export name is @p name. Evaluated by
/// the compiler: every method call compares tables (table_for).
[[nodiscard]] consteval usize table_index(const char* name) {
    for (usize index = 0; index < INTERFACE_TABLE_COUNT; ++index) {
        const char* a = INTERFACE_TABLES[index].export_name;
        const char* b = name;
        while (*a != '\0' && *a == *b) {
            ++a;
            ++b;
        }
        if (*a == '\0' && *b == '\0') return index;
    }
    return INTERFACE_TABLE_COUNT;
}

// =============================================================================
// Objects
// =============================================================================

enum class Kind : u8 {
    Device,
    CommandQueue,
    CommandAllocator,
    Fence,
    CommandList,
    Heap,
    Resource,
    DescriptorHeap,
    QueryHeap,
    CommandSignature,
    RootSignature,
    PipelineState,
    SwapChain,
    // Configuration objects D3D12GetInterface hands out: IUnknown-derived,
    // not ID3D12Object (d3d12_config.cpp).
    SdkConfiguration,
    DeviceFactory,
    DredSettings,
    // Device children of d3d12_library.cpp.
    PipelineLibrary,
    ShaderCacheSession,
    // d3d12_state_object.cpp.
    StateObject,
    LifetimeTracker,
};

/// The vtable (interface table) each kind of object is served with.
[[nodiscard]] constexpr usize table_for(Kind kind) {
    switch (kind) {
    case Kind::Device: return table_index("Device");
    case Kind::CommandQueue: return table_index("CommandQueue");
    case Kind::CommandAllocator: return table_index("CommandAllocator");
    case Kind::Fence: return table_index("Fence");
    case Kind::CommandList: return table_index("GraphicsCommandList");
    case Kind::Heap: return table_index("Heap");
    case Kind::Resource: return table_index("Resource");
    case Kind::DescriptorHeap: return table_index("DescriptorHeap");
    case Kind::QueryHeap: return table_index("QueryHeap");
    case Kind::CommandSignature: return table_index("CommandSignature");
    case Kind::RootSignature: return table_index("RootSignature");
    case Kind::PipelineState: return table_index("PipelineState");
    case Kind::SwapChain: return table_index("SwapChain");
    case Kind::SdkConfiguration: return table_index("SdkConfiguration");
    case Kind::DeviceFactory: return table_index("DeviceFactory");
    case Kind::DredSettings: return table_index("DredSettings");
    case Kind::PipelineLibrary: return table_index("PipelineLibrary");
    case Kind::ShaderCacheSession: return table_index("ShaderCacheSession");
    case Kind::StateObject: return table_index("StateObject");
    case Kind::LifetimeTracker: return table_index("LifetimeTracker");
    }
    return INTERFACE_TABLE_COUNT;
}

/// ID3D12Object private data: bytes and interfaces share one GUID namespace
/// (Learn, ID3D12Object::SetPrivateDataInterface).
struct PrivateData {
    std::unordered_map<Guid, std::vector<u8>> bytes;
    std::unordered_map<Guid, GuestAddr> interfaces;
};

struct Object {
    explicit Object(Kind object_kind) : kind(object_kind) {}
    virtual ~Object() = default;
    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;

    Kind kind;
    /// The interface pointer handed to the guest.
    GuestAddr address{0};
    /// The owning ID3D12Device (0 for the device itself).
    GuestAddr device{0};
    /// Atomic: AddRef, and a Release that leaves a reference, run under the
    /// shared lock (Frontend::shared_ref_count); a Release that would end
    /// the object takes the exclusive one.
    std::atomic<u32> ref_count{1};
    /// Learn (MakeResident): calls are counted, and an object is created with
    /// one. At 0 it is evicted.
    std::atomic<u32> residency{1};
    /// Never reused, so a descriptor or recorded command naming an object by
    /// address can tell it from a later object at the same address.
    u64 serial{0};
    PrivateData private_data;
    /// The ID3DDestructionNotifier tear-off (0 until first asked for): a
    /// second interface pointer of this object, sharing its reference count.
    GuestAddr notifier{0};
    /// RegisterDestructionCallback entries, run in registration order once
    /// the object is destroyed.
    struct DestructionCallback {
        u32 id{0};
        GuestAddr function{0};
        GuestAddr data{0};
    };
    std::vector<DestructionCallback> destruction_callbacks;
    u32 next_callback_id{1};
    /// Other tear-offs (DRED, tools, configuration, compatibility, pageable
    /// tools), by interface table: second pointers of this object sharing
    /// its reference count, made on first QueryInterface.
    std::vector<std::pair<usize, GuestAddr>> tearoff_pointers;
};

/// The DRED settings one ID3D12DeviceRemovedExtendedDataSettings2 edits:
/// the process's global state, or a device factory's own (Learn,
/// ID3D12DeviceFactory; measured, a01d factory_state).
struct DredConfig {
    u32 auto_breadcrumbs{0};  ///< D3D12_DRED_ENABLEMENT
    u32 page_fault{0};
    u32 watson{0};
    u32 breadcrumb_context{0};
    bool markers_only{false};
};

struct Device final : Object {
    Device() : Object(Kind::Device) {}
    /// Raises fast_entry_generation() (Frontend::device_entry's cache).
    ~Device() override;
    u32 feature_level{0};
    /// GetDeviceRemovedReason; S_OK while the device is usable. Atomic: read
    /// by shared-lock calls (d3d12_lock.hpp); it leaves S_OK once, under
    /// Frontend::m_remove_mutex.
    std::atomic<u32> removed_reason{0};
    /// D3D12_DEVICE_FLAGS of the configuration the device was created with
    /// (ID3D12DeviceConfiguration::GetDesc).
    u32 configuration_flags{0};
    /// ID3D12DeviceTools::SetNextAllocationAddress (0: none pending).
    u64 next_allocation_va{0};
};

struct SdkConfiguration final : Object {
    SdkConfiguration() : Object(Kind::SdkConfiguration) {}
};

struct DeviceFactory final : Object {
    DeviceFactory() : Object(Kind::DeviceFactory) {}
    u32 flags{0};  ///< D3D12_DEVICE_FACTORY_FLAGS
    DredConfig dred{};
};

struct PipelineLibrary final : Object {
    PipelineLibrary() : Object(Kind::PipelineLibrary) {}
    struct Entry {
        std::u16string name;
        u64 digest{0};  ///< PipelineState::cache_digest
        bool compute{false};
        bool from_stream{false};
        /// The stored or first loaded pipeline (no reference: measured,
        /// StorePipeline leaves the count alone), handed out while alive.
        GuestAddr live{0};
        u64 live_serial{0};
    };
    /// Held for every use of the entries: the library's calls run side by
    /// side under the shared frontend lock.
    mutable std::mutex mutex;
    std::vector<Entry> entries;
    /// The entry stored under @p name, or null; valid until the next add.
    [[nodiscard]] Entry* find(const std::u16string& name) {
        const auto at = m_by_name.find(name);
        return at != m_by_name.end() ? &entries[at->second] : nullptr;
    }
    void add(Entry entry) {
        m_by_name.insert_or_assign(entry.name, entries.size());
        entries.push_back(std::move(entry));
    }

private:
    /// A game's library holds tens of thousands of names, and every Load*
    /// looks one up under the lock.
    std::unordered_map<std::u16string, usize> m_by_name;
};

/// The values of one shader cache identifier, shared by its sessions.
struct ShaderCacheStore {
    u64 version{0};
    u32 open_sessions{0};
    bool delete_on_destroy{false};
    std::map<std::vector<u8>, std::vector<u8>> values;
    /// D3D12_SHADER_CACHE_MODE_DISK: the file the values persist in
    /// (d3d12_shader_cache_disk.hpp); null for a memory cache.
    std::unique_ptr<ShaderCacheFile> file;
};

struct ShaderCacheSession final : Object {
    ShaderCacheSession() : Object(Kind::ShaderCacheSession) {}
    Guid identifier{};
    u32 mode{0};
    u32 flags{0};
    u32 memory_bytes{0};
    u32 memory_entries{0};
    u32 file_bytes{0};
    u64 version{0};
    std::shared_ptr<ShaderCacheStore> store;
};

struct LifetimeTracker final : Object {
    LifetimeTracker() : Object(Kind::LifetimeTracker) {}
    /// The ID3D12LifetimeOwner (no reference: measured).
    GuestAddr owner{0};
};

struct DredSettings final : Object {
    DredSettings() : Object(Kind::DredSettings) {}
    /// The factory whose settings these are; 0 for the global state.
    GuestAddr factory{0};
};

// -----------------------------------------------------------------------------
// Memory, heaps and resources
// -----------------------------------------------------------------------------

struct Resource;

/// The buffers of one Memory by GPU VA (Frontend::buffer_words_from_va).
/// Never changed once a thread can see it.
struct BufferSpans {
    /// From `start` to the next piece, `end` is the smallest end of a buffer
    /// that holds the VA (aliased placements may overlap); 0: none does.
    struct Piece {
        u64 start;
        u64 end;
        /// The write marks of the buffers that hold the VA: @c marks from
        /// @c first_mark. Not marked: one of them is written in other ways.
        u32 first_mark;
        u16 mark_count;
        bool writes_marked;
    };
    std::vector<Piece> pieces;  ///< by start
    std::vector<::vitreo::graphics::GpuWriteMark*> marks;
};

/// A block of GPU memory: an ID3D12Heap's, or the implicit heap of a committed
/// resource. Buffers are windows of `backend->buffer()`.
struct Memory {
    ~Memory() { delete spans.load(std::memory_order_relaxed); }
    /// Shared with the aliases OpenSharedHandle makes (below).
    std::shared_ptr<::vitreo::graphics::BackendHeap> backend;
    /// An alias: the same bytes under another GPU VA, as an opened shared
    /// heap or resource has (measured, a04s: the opened buffer's VA
    /// differs). Keeps the source alive; the guest mapping is the source's.
    std::shared_ptr<Memory> source;
    u64 size{0};
    /// GPU virtual address of byte 0 (every buffer VA is va + its offset).
    u64 va{0};
    /// CPU-visible memory: the persistent guest mapping of byte 0.
    GuestAddr guest{0};
    usize guest_size{0};
    bool cpu_visible{false};
    /// The guest mapping is a write-watched allocation of the process's
    /// virtual memory (D3D12_HEAP_FLAG_ALLOW_WRITE_WATCH).
    bool write_watched{false};
    /// The guest mapping is the guest's own memory (an existing heap): never
    /// unmapped here.
    bool external_guest{false};
    /// D3D12_HEAP_TYPE_UPLOAD: only the CPU writes it, so its bytes are what
    /// the GPU reads (Frontend::read_upload_va).
    bool upload{false};
    /// Logical width of an ordinary, nonshared committed UPLOAD buffer.
    u64 committed_upload_bytes{0};
    /// The live buffer resources in this memory (Frontend::note_buffer),
    /// under Frontend::m_buffer_spans_mutex.
    std::vector<const Resource*> buffers;
    /// `buffers` for a lookup without a lock; null until one asks after a
    /// buffer came or went. What it replaces stays readable for whoever holds
    /// the frontend lock shared (Frontend::m_retired_spans).
    mutable std::atomic<const BufferSpans*> spans{nullptr};
    /// The live placed buffers and GPU-written textures by the bytes they
    /// take, under Frontend::m_buffer_spans_mutex: one placed over another
    /// shares its write marks.
    struct Placement {
        const Resource* resource;
        u64 start;
        u64 end;
    };
    std::vector<Placement> placements;
};

/// D3D12_HEAP_PROPERTIES.
struct HeapProperties {
    u32 type{0};
    u32 cpu_page_property{0};
    u32 memory_pool_preference{0};
    u32 creation_node_mask{0};
    u32 visible_node_mask{0};
};

struct Heap final : Object {
    Heap() : Object(Kind::Heap) {}
    u64 size{0};
    HeapProperties properties{};
    u64 alignment{0};
    u32 flags{0};
    /// D3D12_COMPATIBILITY_SHARED_FLAGS (ID3D12CompatibilityDevice).
    u32 compatibility_flags{0};
    std::shared_ptr<Memory> memory;
    /// Tile-pool memory UpdateTileMappings points reserved resources at.
    /// Not the placement heap's bytes: a placed resource in this heap does
    /// not alias a reserved mapping of the same tile index.
    std::shared_ptr<::vitreo::graphics::BackendTilePool> tile_pool;
    u64 tile_count{0};
};

/// One reserved resource's tiles. Indexes follow the backend's tiled layout
/// (D3D11 TiledState): buffers are a row of 64 KiB tiles; a texture's
/// non-packed mips are boxes of tile_width x tile_height, then each slice's
/// packed tail. Absent from `mapped` means NULL (no memory).
struct ReservedTiles {
    struct Binding {
        std::shared_ptr<::vitreo::graphics::BackendTilePool> pool;
        u64 pool_tile{0};
    };
    ~ReservedTiles() {
        for (const auto& [index, binding] : mapped) {
            (void)index;
            if (binding.pool) binding.pool->unreference(binding.pool_tile);
        }
    }
    ReservedTiles() = default;
    ReservedTiles(const ReservedTiles&) = delete;
    ReservedTiles& operator=(const ReservedTiles&) = delete;

    bool buffer{false};
    u32 tile_width{1};
    u32 tile_height{1};
    u32 mip_levels{1};
    u32 array_size{1};
    u32 standard_mips{0};
    u32 packed_tiles{0};
    u32 tiles_per_slice{0};
    u32 total_tiles{0};
    std::vector<u32> mip_first;
    std::vector<u32> mip_tiles_x;
    std::vector<u32> mip_tiles_y;
    std::map<u32, Binding> mapped;
    /// How many of this resource's tiles show one pool tile. Two or more
    /// makes the resource self-aliased (the backend fences blits on it).
    std::map<std::pair<::vitreo::graphics::BackendTilePool*, u64>, u32> uses;
    u32 shared_tiles{0};
    /// One bit per tile, 1 = mapped, as the queue has applied the mappings
    /// (UpdateTileMappings / CopyTileMappings run in queue order, after the
    /// work submitted before them): the buffer residency a shader's status
    /// reads (tiled resources tier 2, DxbcTranslationOptions::tiled_status).
    std::shared_ptr<std::vector<u32>> resident =
        std::make_shared<std::vector<u32>>();
};

/// What one reserved tile should show after a mapping update. A null pool
/// unmaps it.
struct TileAssignment {
    std::shared_ptr<::vitreo::graphics::BackendTilePool> pool;
    u64 pool_tile{::vitreo::graphics::BACKEND_TILE_UNMAPPED};
};

struct TiledLayout;
struct Resource;
/// The tiling GetResourceTiling reports for a reserved resource this device
/// created (d3d12_queue.cpp): the standard tile shape and the backend's own
/// standard-mip count and packed tail. False for anything else.
[[nodiscard]] bool reserved_tiled_layout(const Resource& resource, TiledLayout& layout);

/// GPU virtual address of a reserved buffer. The sparse buffer is not a
/// window of a placement heap, so it has its own VA span.
struct ReservedVa {
    u64 va{0};
    /// Whole tiles of address space (the sparse allocation).
    u64 bytes{0};
    /// D3D12_RESOURCE_DESC::Width: the bytes the resource owns.
    u64 resource_bytes{0};
    ::vitreo::graphics::BackendBuffer* buffer{nullptr};
    /// ReservedTiles::resident of the buffer (a root descriptor's status).
    std::shared_ptr<std::vector<u32>> resident;
};

/// D3D12_RESOURCE_DESC1 (the D3D12_RESOURCE_DESC superset).
struct ResourceDescription {
    u32 dimension{0};
    u64 alignment{0};
    u64 width{0};
    u32 height{0};
    u32 depth_or_array_size{0};
    u32 mip_levels{0};
    u32 format{0};
    u32 sample_count{0};
    u32 sample_quality{0};
    u32 layout{0};
    u32 flags{0};
    /// D3D12_MIP_REGION (RESOURCE_DESC1 only).
    u32 mip_region[3]{};
    /// A buffer created with D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_
    /// STRUCTURE: GetDesc no longer names the flag (measured, a02), but the
    /// acceleration-structure barrier accesses still need it.
    bool acceleration_structure{false};
    /// Created with castable formats outside its own typeless family
    /// (Learn, "Format casting"; relaxed format casting): its views may
    /// reinterpret the format, so the backend texture is made for that.
    bool cast_views{false};
};

/// DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE (189) /
/// SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE (190), dxgiformat.h.
inline constexpr u32 kFeedbackMinMipFormat = 189;
inline constexpr u32 kFeedbackRegionUsedFormat = 190;
[[nodiscard]] inline bool is_feedback_format(u32 f) {
    return f == kFeedbackMinMipFormat || f == kFeedbackRegionUsedFormat;
}

struct Resource final : Object {
    Resource() : Object(Kind::Resource) {}
    ResourceDescription desc{};
    HeapProperties heap_properties{};
    u32 heap_flags{0};
    /// D3D12_COMPATIBILITY_SHARED_FLAGS (ID3D12CompatibilityDevice).
    u32 compatibility_flags{0};
    bool committed{false};
    bool placed{false};
    bool reserved{false};
    /// Placed: the ID3D12Heap (no COM reference: see create_placed_resource).
    GuestAddr heap_object{0};
    /// Buffers (and placed textures): the memory and this resource's offset in
    /// it. A buffer's GPU VA is memory->va + offset.
    std::shared_ptr<Memory> memory;
    u64 offset{0};
    /// The bytes a placed resource takes of its heap.
    u64 placed_bytes{0};
    /// Where the GPU's writes to it are noted (graphics::GpuWriteMark). None:
    /// only the CPU writes it, and work that counts as writing anything.
    /// Placed resources that overlap share marks. Set before the program can
    /// name the resource (Frontend::note_resource).
    std::vector<::vitreo::graphics::GpuWriteMark*> write_marks;
    /// False: it can be written without a mark (memory shared with another
    /// device or process, tiles mapped elsewhere too).
    bool writes_marked{false};
    [[nodiscard]] bool gpu_unwritten() const { return writes_marked && write_marks.empty(); }
    /// Reserved buffer: sparse address space, no placement-heap window.
    std::unique_ptr<::vitreo::graphics::BackendBuffer> tiled_buffer;
    std::shared_ptr<ReservedVa> reserved_va;
    std::unique_ptr<ReservedTiles> tiles;
    std::shared_ptr<::vitreo::graphics::BackendTexture2D> texture;
    std::shared_ptr<::vitreo::graphics::BackendTexture3D> texture3d;
    ::vitreo::graphics::PixelFormat pixel_format{::vitreo::graphics::PixelFormat::Unknown};
    u32 initial_state{0};
    /// A sampler feedback map (formats 189 / 190): no backend texture; its
    /// opaque storage (graphics/shaders/sampler_feedback_layout.hpp) lives
    /// in `memory` at `offset`, like a buffer's, and its UAVs are raw views
    /// of it.
    bool feedback_map{false};
    ::vitreo::graphics::sampler_feedback::Geometry feedback{};
    /// Outstanding Map calls (D3D12 maps are reference counted).
    /// Outstanding Map calls. Map / Unmap run under the SHARED frontend
    /// lock (Learn, ID3D12Resource::Map: "Map and Unmap can be called by
    /// multiple threads safely. Nested Map calls are supported and are
    /// ref-counted"), so the count is atomic.
    std::atomic<u32> map_count{0};
    /// A swap chain back buffer: the chain that owns it (IDXGISwapChain).
    GuestAddr swap_chain{0};
    /// Typed buffer views (Buffer<T> / RWBuffer<T>), created on first use and
    /// owned here so they die with the resource. Keyed by (view format,
    /// first element, element count, UAV, component mapping). Hashed: a
    /// pooled buffer viewed at thousands of offsets made the ordered map's
    /// walk a visible part of every replayed draw.
    struct TypedViewKey {
        u32 format{0};
        u64 first{0};
        u32 count{0};
        bool uav{false};
        u16 mapping{0};
        bool operator==(const TypedViewKey&) const = default;
    };
    struct TypedViewKeyHash {
        usize operator()(const TypedViewKey& k) const noexcept {
            u64 h = 1469598103934665603ull;
            const auto mix = [&](u64 v) { h = (h ^ v) * 1099511628211ull; };
            mix(k.format);
            mix(k.first);
            mix(k.count);
            mix((u64{k.uav} << 16) | k.mapping);
            return static_cast<usize>(h ^ (h >> 29));
        }
    };
    std::unordered_map<TypedViewKey,
                       std::unique_ptr<::vitreo::graphics::BackendTextureBuffer>,
                       TypedViewKeyHash>
        typed_views;
    /// The texture buffers of its typed SRVs in heap windows, null for a view
    /// the backend makes none of. A slot keeps the texture it holds, so these
    /// may go at any time; dropped together at kMaxWindowTypedViews (an
    /// allocator that places buffers in it names ever new ranges).
    static constexpr usize kMaxWindowTypedViews = 4096;
    std::unordered_map<TypedViewKey,
                       std::shared_ptr<::vitreo::graphics::BackendTextureBuffer>,
                       TypedViewKeyHash>
        window_typed_views;

    [[nodiscard]] bool is_buffer() const {
        return desc.dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    }
    [[nodiscard]] u64 gpu_va() const {
        if (!is_buffer()) return 0;
        if (reserved_va) return reserved_va->va;
        return memory ? memory->va + offset : 0;
    }
    [[nodiscard]] ::vitreo::graphics::BackendBuffer* buffer() const {
        if (feedback_map) return memory && memory->backend ? memory->backend->buffer() : nullptr;
        if (!is_buffer()) return nullptr;
        if (tiled_buffer) return tiled_buffer.get();
        return memory && memory->backend ? memory->backend->buffer() : nullptr;
    }
    [[nodiscard]] u32 array_size() const {
        return desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                   ? 1u
                   : desc.depth_or_array_size;
    }
    [[nodiscard]] u32 subresource_count() const;
};

/// One D3D12_GLOBAL_BARRIER, D3D12_TEXTURE_BARRIER or D3D12_BUFFER_BARRIER
/// as an app wrote it (fields a kind does not have stay 0).
struct EnhancedBarrier {
    u32 sync_before{0};
    u32 sync_after{0};
    u32 access_before{0};
    u32 access_after{0};
    u32 layout_before{0};
    u32 layout_after{0};
    u32 index_or_first_mip{0};
    u32 num_mips{0};
    u32 first_slice{0};
    u32 num_slices{0};
    u32 first_plane{0};
    u32 num_planes{0};
    u32 flags{0};
    u64 offset{0};
    u64 size{0};
};

struct PipelineState;
/// A graphics stage of @p pso reaches a UAV one of its shaders declares, or
/// writes stream output.
[[nodiscard]] bool pipeline_writes_from_graphics(const PipelineState& pso);
/// A stage of @p pso before the pixel shader reads a texture.
[[nodiscard]] bool pipeline_reads_vertex_textures(const PipelineState& pso);
/// GPU stages the barriers of one call order: after[s] is the mask of stages
/// (GraphicsBackendDevice::kStage*) whose later work waits for the earlier
/// work of stage s (0 vertex, 1 fragment, 2 compute and copies).
struct StageOrder {
    std::array<u8, 3> after{};
    void add(u32 before_mask, u32 after_mask) {
        for (u32 s = 0; s < after.size(); ++s) {
            if ((before_mask >> s & 1u) != 0) after[s] |= static_cast<u8>(after_mask);
        }
    }
    /// One stage_barrier per distinct second scope.
    void record(::vitreo::graphics::GraphicsBackendDevice& backend) const;
};
/// Around copies and dispatches the replay itself runs on an attachment, which
/// no barrier of the application's names: they follow the drawing before them,
/// and what follows that drawing follows them.
class AttachmentCopies {
public:
    explicit AttachmentCopies(::vitreo::graphics::GraphicsBackendDevice& backend);
    ~AttachmentCopies();
    AttachmentCopies(const AttachmentCopies&) = delete;
    AttachmentCopies& operator=(const AttachmentCopies&) = delete;

private:
    ::vitreo::graphics::GraphicsBackendDevice& m_backend;
};
/// The stages that access a resource in D3D12_RESOURCE_STATES @p state.
[[nodiscard]] u32 stages_of_state(u32 state);
/// stages_of_state in a list that reaches no UAV from a graphics stage and
/// reads no texture before the pixel shader: UAVs are the dispatches', and
/// NON_PIXEL_SHADER_RESOURCE of a @p texture is.
[[nodiscard]] u32 common_stages_of_state(u32 state, bool texture);
/// The stages of a D3D12_BARRIER_SYNC mask, 0 for NONE.
[[nodiscard]] u32 stages_of_sync(u32 sync);

/// The runtime's checks of enhanced barriers and initial layouts
/// (d3d12_barrier.cpp): nullptr when valid, else why not.
[[nodiscard]] const char* barrier_sync_access_violation(const EnhancedBarrier& b,
                                                        u32 list_type);
[[nodiscard]] const char* buffer_barrier_violation(const EnhancedBarrier& b,
                                                   const Resource* r,
                                                   u32 list_type);
[[nodiscard]] const char* texture_barrier_violation(const EnhancedBarrier& b,
                                                    const Resource* r,
                                                    u32 list_type);
[[nodiscard]] const char* initial_layout_violation(const ResourceDescription& d,
                                                   u32 layout);
/// Whether a valid enhanced barrier of D3D12_BARRIER_TYPE @p type ends
/// render-target or depth-stencil writes (d3d12_barrier.cpp): the
/// enhanced-barrier form of ResourceBarrier's transition out of
/// RENDER_TARGET / DEPTH_WRITE, after which the backend's
/// attachment_barrier must make the rendered texels visible.
[[nodiscard]] bool ends_attachment_writes(const EnhancedBarrier& b, u32 type);

// -----------------------------------------------------------------------------
// Descriptors
// -----------------------------------------------------------------------------

/// D3D12_SAMPLER_DESC2 (the superset of D3D12_SAMPLER_DESC and of a static
/// sampler), as an app wrote it.
struct SamplerState {
    u32 filter{0};
    u32 address_u{0};
    u32 address_v{0};
    u32 address_w{0};
    float mip_lod_bias{0.0f};
    u32 max_anisotropy{0};
    u32 comparison_func{0};
    std::array<u32, 4> border{};  ///< float bits, or uints with UINT_BORDER
    float min_lod{0.0f};
    float max_lod{0.0f};
    u32 flags{0};
    bool operator==(const SamplerState&) const = default;
};

enum class DescriptorType : u8 { None, Cbv, Srv, Uav, Rtv, Dsv, Sampler };

/// One descriptor-heap record: a view description as Create*View saw it. The
/// resource is named by address and serial, never by pointer, so a record left
/// behind by a released resource resolves to nothing instead of freed memory.
struct Descriptor {
    DescriptorType type{DescriptorType::None};
    /// True when the view was created with a null description (the
    /// resource's own format and dimension).
    bool default_view{false};
    /// A buffer SRV: the classes of typed declarations (typed_class_index) that
    /// cannot read it from a texture buffer (typed_texture_class). A vertex
    /// shader that fetches through its draw's record has no other read
    /// (Replayer::vertex_program).
    u8 untextured{0};
    /// Nothing that writes with a mark writes what it views
    /// (Resource::gpu_unwritten), or it views nothing.
    bool gpu_unwritten{false};
    GuestAddr resource{0};
    u64 resource_serial{0};
    GuestAddr counter{0};
    u64 counter_serial{0};
    /// Borrowed from the texture of the same live resource serial.
    ::vitreo::graphics::BackendPreparedTextureView prepared_texture{};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wgnu-anonymous-struct"
#pragma clang diagnostic ignored "-Wnested-anon-types"
    /// A heap has up to a million records, and none is a view and a sampler.
    union {
        struct {
            u32 dimension{0};
            u32 format{0};
            u64 counter_offset{0};
            u32 component_mapping{0};
            u32 flags{0};
            /// Buffer views: FirstElement / NumElements / StructureByteStride.
            /// A CBV keeps its GPU VA in `first_element` and SizeInBytes in
            /// `num_elements`.
            u64 first_element{0};
            u32 num_elements{0};
            u32 structure_stride{0};
            /// Texture views: mip and slice windows (W slices for Texture3D
            /// UAV/RTV).
            u32 most_detailed_mip{0};
            u32 mip_levels{0};
            u32 first_slice{0};
            u32 array_size{0};
            u32 plane_slice{0};
            float min_lod{0.0f};
        };
        /// Only when `type` is Sampler.
        SamplerState sampler;
    };
#pragma clang diagnostic pop

    /// A shader that reads it may read what the GPU wrote.
    [[nodiscard]] bool reaches_gpu_writes() const {
        return !gpu_unwritten && (type == DescriptorType::Srv || type == DescriptorType::Uav ||
                                  type == DescriptorType::Cbv);
    }
    /// A texture view that is not an array view, of a type that has one.
    [[nodiscard]] bool has_flat_texture_view() const {
        return (type == DescriptorType::Srv || type == DescriptorType::Uav) &&
               (dimension == D3D12_SRV_DIMENSION_TEXTURE1D ||
                dimension == D3D12_SRV_DIMENSION_TEXTURE2D ||
                dimension == D3D12_SRV_DIMENSION_TEXTURE2DMS ||
                dimension == D3D12_SRV_DIMENSION_TEXTURECUBE);
    }
    [[nodiscard]] bool has_array_texture_view() const {
        return (type == DescriptorType::Srv || type == DescriptorType::Uav) &&
               (dimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY ||
                dimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY ||
                dimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY ||
                dimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY);
    }
    /// A texture view whose alpha Metal's border colour misses.
    [[nodiscard]] bool misplaces_border_alpha() const {
        return type == DescriptorType::Srv && resource != 0 &&
            dimension != D3D12_SRV_DIMENSION_BUFFER && d3d_border_alpha_misplaced(format);
    }

    [[nodiscard]] bool identical_buffer_srv(const Descriptor& other) const {
        return type == DescriptorType::Srv && other.type == type &&
            dimension == D3D12_SRV_DIMENSION_BUFFER && other.dimension == dimension &&
            !default_view && !other.default_view &&
            resource == other.resource && resource_serial == other.resource_serial &&
            format == other.format && flags == other.flags &&
            first_element == other.first_element && num_elements == other.num_elements &&
            structure_stride == other.structure_stride &&
            component_mapping == other.component_mapping;
    }
};
static_assert(std::is_trivially_copyable_v<Descriptor>);
static_assert(sizeof(Descriptor) == 120);

/// The records of a descriptor heap. An empty one is all zero bytes, so a
/// heap starts as zeroed pages: programs make heaps of a million slots, and a
/// slot takes memory once it is written.
class DescriptorRecords {
public:
    void allocate(usize count);
    [[nodiscard]] usize size() const { return m_count; }
    [[nodiscard]] Descriptor* data() { return m_records.get(); }
    [[nodiscard]] const Descriptor* data() const { return m_records.get(); }
    [[nodiscard]] Descriptor& operator[](usize i) { return m_records[i]; }
    [[nodiscard]] const Descriptor& operator[](usize i) const { return m_records[i]; }

private:
    struct Free {
        void operator()(Descriptor* records) const { std::free(records); }
    };
    std::unique_ptr<Descriptor[], Free> m_records;
    usize m_count{0};
};

void prepare_texture_srv(Descriptor& view, const Resource& resource);

/// The graphics::kTypedBufferTexture* bit of the texture buffer a heap window
/// keeps for @p view, a typed buffer SRV of @p resource; 0 for a view that is
/// read as raw memory only: a format or component mapping Metal's texture
/// buffers do not have, a tiled buffer, or a view past the resource's end.
[[nodiscard]] u32 typed_texture_class(const Descriptor& view, const Resource& resource);
/// Descriptor::untextured of @p view.
[[nodiscard]] u8 untextured_classes(const Descriptor& view, const Resource* resource);
/// How many classes there are, and one's place among them (its bit in
/// Descriptor::untextured).
inline constexpr u32 kTypedClasses = 3;
[[nodiscard]] u32 typed_class_index(u32 texture_class);

/// The views an array of a shader can name: a descriptor has to be of the
/// class and kind its declaration says.
struct ArrayViews {
    DescriptorType type{DescriptorType::None};
    bool buffers{true};
    bool textures{true};
    bool operator==(const ArrayViews&) const = default;
};

/// The regions of a heap window's table past the first that a shader reads, or
/// that a window has.
struct HeapWindowRegions {
    /// Residency companions and UAV counters.
    bool aux{false};
    /// graphics::kDescriptorHeapWindowUintAliasRegion.
    bool uint_alias{false};
    /// graphics::kDescriptorHeapWindowArrayRegion.
    bool array_views{false};
    [[nodiscard]] bool hold(const HeapWindowRegions& read) const {
        return (!read.aux || aux) && (!read.uint_alias || uint_alias) &&
               (!read.array_views || array_views);
    }
    void add(const HeapWindowRegions& more) {
        aux |= more.aux;
        uint_alias |= more.uint_alias;
        array_views |= more.array_views;
    }
    [[nodiscard]] u32 bits() const {
        return static_cast<u32>(aux) | (static_cast<u32>(uint_alias) << 1u) |
               (static_cast<u32>(array_views) << 2u);
    }
};

/// Half-open slot range within a descriptor heap, excluding its sentinel.
struct HeapWindowRange {
    u32 begin;
    u32 end;
    u8 residue_mask{0xf};
    bool runtime_bound{false};
};

/// Resource binding tier 2 (Learn, "Hardware Tiers": a stage's SRVs reach
/// the whole heap): a shader-visible CBV/SRV/UAV heap as the GPU reads it.
/// `table` is a persistent backend table of records.size() + 2 slots, slot k
/// heap descriptor k, then one always null (the sentinel a heap window's
/// out-of-range element reads, DxbcTranslationOptions::heap_window) and one
/// buffer of zeros (graphics::kDescriptorHeapWindowExtraSlots).
/// `side` holds kDescriptorHeapWindowSideWords uints per slot: the view
/// entry Replayer::bind_view returns, and 1 for a null descriptor. A write
/// to the heap marks its slot dirty; replay resolves the dirty slots the
/// shader can read before it draws. Full-heap readers drain the worklist.
/// Every CBV, SRV and UAV record is resolved as its own view type; an
/// empty (never written) or sampler record is null in the window.
///
/// The table has at least 2 * (count + 2) slots, slot count + 2 + k holding
/// heap slot k's auxiliary descriptor (graphics::kDescriptorHeapWindowAux
/// Binding): a typed buffer SRV's texture buffer (`typed_textures[k]`), and
/// once a shader reads them (`aux`) a texture view's residency companion and
/// a UAV's counter.
/// `uint_alias`: a region holds R32_UINT texture views of R32_FLOAT UAVs for
/// bitwise float atomics. `array_views`: a region holds the views as array
/// declarations read them (graphics::kDescriptorHeapWindowArrayRegion): of
/// every array view, and of another one that such a declaration reaches
/// (DescriptorHeap::reach_array_views). Either is made by the first draw of a
/// shader that reads it; the table it replaces is kept in `retired` (draws
/// recorded before still name it).
/// `residency_id[k]` is heap slot k's buffer residency record id (side
/// word graphics::kDescriptorHeapWindowResidencyWord), `residency_slot[r -
/// 1]` the slot of id r (~0u: free).
/// `typed_views`, behind the side words in the same buffer, has the
/// graphics::kTypedViewWords of each slot that a vertex shader reads which
/// fetches through its draw's record (VERTEX_RECORD_VIEWS_BINDING).
struct HeapWindowMirror {
    std::unique_ptr<::vitreo::graphics::BackendDescriptorTable> table;
    std::unique_ptr<::vitreo::graphics::BackendHeap> side;
    u32* side_words{nullptr};
    u32* typed_views{nullptr};
    /// Where they start in the side buffer of a window of @p slots slots.
    [[nodiscard]] static u64 typed_views_offset(u64 slots);
    u32 count{0};
    HeapWindowRegions regions{};
    std::vector<u8> typed_textures;
    /// 1 for a slot that has a view in the array region.
    std::vector<u8> array_bound;
    std::vector<std::unique_ptr<::vitreo::graphics::BackendDescriptorTable>> retired;
    /// One-based position in dirty_list by slot, or zero for a clean slot.
    /// Replay owns both: writers leave their slots in DescriptorHeap::
    /// slot_groups, and a sync takes them from there (take_writes).
    std::vector<u32> dirty_position;
    std::vector<u32> dirty_list;
    /// Dirty slots whose records have matched the preceding clean record
    /// on every write. Replay still validates the live backing and binding.
    std::vector<u8> repeated_writes;
    bool repeat_prepared_srvs{false};
    bool repeat_buffer_srvs{false};
    /// Exclusive upper bound on dirty slots. Bounded removals may leave a
    /// conservative value until the next suffix scan or full drain.
    u32 dirty_end{0};
    /// Earliest pending slot, initialized by the first runtime-bounded sync.
    /// The heap's end denotes no pending slots.
    std::optional<u32> dirty_begin;
    /// Exclusive dirty bounds by absolute slot modulo four. A filtered
    /// scan initializes these. Removals may leave a
    /// conservative bound, but a newly dirty slot must extend it.
    std::optional<std::array<u32, 4>> dirty_residue_ends;
    /// A prefix of the dirty list excluded by the given filtered suffixes.
    /// The prefix's exclusive ends may overestimate after bounded removals.
    struct DirtyResiduePrefix {
        std::array<u32, 4> suffixes;
        std::array<u32, 4> ends;
        usize size;
    };
    std::optional<DirtyResiduePrefix> dirty_residue_prefix;
    /// Mark a slot already bounded by the caller. A batch extends the
    /// global and residue bounds once when it finishes marking its span.
    bool mark_dirty_slot(u32 slot, bool repeated) {
        if (dirty_position[slot] != 0) {
            if (!repeated && !repeated_writes.empty()) repeated_writes[slot] = false;
            return false;
        }
        if (!repeated_writes.empty()) repeated_writes[slot] = repeated;
        dirty_list.push_back(slot);
        dirty_position[slot] = static_cast<u32>(dirty_list.size());
        return true;
    }
    void mark_dirty(u32 slot, bool repeated = false) {
        if (slot >= dirty_position.size() || !mark_dirty_slot(slot, repeated)) return;
        if (dirty_begin) *dirty_begin = std::min(*dirty_begin, slot);
        if (slot >= dirty_end) dirty_end = slot + 1u;
        if (dirty_residue_ends) {
            u32& end = (*dirty_residue_ends)[slot & 3u];
            end = std::max(end, slot + 1u);
        }
    }
    /// Mark @p count slots from @p begin (in range); bit k of @p repeated
    /// is slot begin + k's repeat flag.
    void mark_dirty_span(u32 begin, u32 count, u64 repeated);
    /// Remove a dirty slot in O(1). The caller bounds the slot by count.
    [[nodiscard]] bool take_dirty(u32 slot) {
        const u32 position = dirty_position[slot];
        if (position == 0) return false;
        if (dirty_residue_prefix && position <= dirty_residue_prefix->size) {
            auto& size = dirty_residue_prefix->size;
            // Swap-removal may pull an uncertified tail slot into the prefix.
            size = dirty_list.size() == size ? size - 1u : position - 1u;
        }
        const u32 last = dirty_list.back();
        dirty_list[position - 1u] = last;
        dirty_position[last] = position;
        dirty_list.pop_back();
        dirty_position[slot] = 0u;
        return true;
    }
    /// Slots holding an acceleration-structure SRV, re-resolved when the
    /// VA -> structure map changes (Frontend::m_rt_generation).
    std::vector<u32> rt_slots;
    /// Set once the slots a new generation changes are dirty.
    std::atomic<u64> rt_generation{0};
    /// DescriptorHeap::watch() as a sync took it that left no slot dirty.
    /// Replay owns this certificate. Writers end it through the heap's
    /// generation, without touching it.
    std::optional<u64> clean_generation;
    std::vector<u32> residency_id;
    std::vector<u32> residency_slot;
};

/// What the threads writing one group of 64 neighbouring slots share. Learn
/// (ID3D12Device, "Free-threading") lets any thread write descriptors, each
/// slot from one thread at a time, so writers of different slots never wait
/// for each other here: every word holds one bit a slot, and a cache line of
/// its own keeps groups apart.
struct alignas(128) DescriptorSlotGroup {
    static constexpr usize kSlots = 64;
    /// Slots whose records a thread is writing or copying out.
    std::atomic<u64> held{0};
    /// Slots written since replay last took them (DescriptorHeap::take_writes)
    /// and, of those, the ones a write changed: the others only had the
    /// binding they already held written again.
    std::atomic<u64> written{0};
    std::atomic<u64> changed{0};
    /// Slots a sync took from `written` (or resolves again) that the window
    /// does not hold yet. Set before the bit in `written` goes, so that a
    /// slot is always in one of the two until it is resolved
    /// (DescriptorHeap::settled).
    std::atomic<u64> taken{0};
    /// Descriptor::misplaces_border_alpha of each slot, written by its holder.
    std::atomic<u64> misplaced_alpha{0};
    /// Descriptor::untextured, one word a class.
    std::array<std::atomic<u64>, kTypedClasses> untextured{};
    /// Slots whose record an array declaration reads
    /// (DescriptorHeap::reach_array_views), changed by the slot's holder. A
    /// write to the slot ends it.
    std::atomic<u64> array_read{0};
    /// Counts the writes to the group, each while its slots are held: a copy
    /// of records taken after a load of it is current while it reads the same
    /// (ReplayResources::RecordGroup). 0 only while no slot was ever written.
    std::atomic<u32> writes{0};

    [[nodiscard]] static constexpr u64 mask(usize slot, usize count) {
        return (count >= kSlots ? ~u64{0} : (u64{1} << count) - 1u) << (slot % kSlots);
    }
    /// Own @p slots until release(). A holder only copies records, so a wait
    /// (an app writing one slot from two threads, or replay reading a slot
    /// that is written again) is a few nanoseconds.
    void hold(u64 slots) {
        const u64 before = held.fetch_or(slots, std::memory_order_acquire);
        if ((before & slots) != 0) [[unlikely]] hold_contended(slots, before);
    }
    void release(u64 slots) { held.fetch_and(~slots, std::memory_order_release); }

private:
    void hold_contended(u64 slots, u64 before);
};

struct DescriptorHeap final : Object {
    DescriptorHeap() : Object(Kind::DescriptorHeap) {}
    u32 type{0};
    u32 flags{0};
    u32 node_mask{0};
    GuestAddr cpu_base{0};
    usize cpu_reserved{0};
    /// Every heap has one (WARP answers a non-zero GPU start even for a heap
    /// that is not shader visible); 0 only in a heap made outside
    /// CreateDescriptorHeap, which no replay reads.
    u64 gpu_base{0};
    DescriptorRecords records;
    /// Group k covers slots 64k .. 64k + 63.
    std::vector<DescriptorSlotGroup> slot_groups;
    /// One bit per group with a written slot, so that a sync of a large heap
    /// visits only those.
    std::vector<std::atomic<u64>> written_groups;
    /// Descriptor::reaches_gpu_writes of each slot, a word per group, changed
    /// by the slot's holder. Apart from the groups: a draw looks at every
    /// slot its shaders can index.
    std::vector<std::atomic<u64>> gpu_written;
    /// Size the heap: @p count empty records.
    void set_slot_count(usize count);
    [[nodiscard]] DescriptorSlotGroup& slot_group(usize slot) {
        return slot_groups[slot / DescriptorSlotGroup::kSlots];
    }
    /// The heap window mirror, made by the first replay that reads it. Only
    /// the replay owner touches it (window_replay_mutex once replay has
    /// several threads); writers never do.
    std::unique_ptr<HeapWindowMirror> window;
    /// Which repeated writes the window can skip (HeapWindowMirror::
    /// repeat_*_srvs without other regions). A stale one only costs a
    /// resolve: a resolve honours a repeat flag only while the window has no
    /// other region.
    static constexpr u8 kRepeatPrepared = 1;
    static constexpr u8 kRepeatBuffer = 2;
    /// Held through sync and binding by parallel-replay workers and
    /// Close-time translations.
    std::mutex window_replay_mutex;
    struct PublishedWindow {
        // Odd while replay can change the mirror. Only its ordered replay
        // owner writes, and all fields participate in the same sequence.
        std::atomic<u64> sequence{0};
        std::atomic<::vitreo::graphics::BackendDescriptorTable*> table{nullptr};
        std::atomic<::vitreo::graphics::BackendBuffer*> side{nullptr};
        std::atomic<u64> generation{0};
        std::atomic<u64> rt_generation{0};
        std::atomic<u32> regions{0};
    };
    PublishedWindow published_window;
    /// The window's table and side buffer as the last sync left them, for a
    /// translation at Close: it binds them without waiting for a sync, which
    /// holds window_replay_mutex while it resolves. A stale one is harmless
    /// (the replaced table is kept, and execute refuses the translation).
    struct WindowShape {
        ::vitreo::graphics::BackendDescriptorTable* table{nullptr};
        ::vitreo::graphics::BackendBuffer* side{nullptr};
        HeapWindowRegions regions{};
    };
    BriefMutex window_shape_mutex;
    WindowShape window_shape;
    void note_window_shape(const HeapWindowMirror* mirror);

    /// Name the records as they stand, for unchanged_since(): taken before
    /// they are read. Any thread.
    [[nodiscard]] u64 watch() const {
        const u64 now = m_generation.load(std::memory_order_seq_cst);
        if ((now & 1u) != 0) return now;
        return m_generation.fetch_or(1u, std::memory_order_seq_cst) | 1u;
    }
    /// Whether no write that finished before this call came after the
    /// watch() that returned @p watched.
    [[nodiscard]] bool unchanged_since(u64 watched) const {
        return m_generation.load(std::memory_order_acquire) == watched;
    }
    /// The kRepeat* the window skips now (a sync sets them, writers read them).
    void set_repeat_checks(u8 checks) {
        if (m_repeat_checks.load(std::memory_order_relaxed) != checks) {
            m_repeat_checks.store(checks, std::memory_order_relaxed);
        }
    }
    /// Move the slots written since the last call into @p mirror's dirty
    /// list. The replay owner, after a watch().
    void take_writes(HeapWindowMirror& mirror);
    /// Have the replay owner resolve @p slot again though nothing wrote it.
    void take_again(HeapWindowMirror& mirror, u32 slot) {
        slot_group(slot).taken.fetch_or(DescriptorSlotGroup::mask(slot, 1u), std::memory_order_seq_cst);
        mirror.mark_dirty(slot);
    }
    /// Whether the window holds the records of @p ranges as the writes that
    /// finished before this call left them. Any thread, without a lock; false
    /// for more slots than a look at each group is worth.
    [[nodiscard]] bool settled(std::span<const HeapWindowRange> ranges) const;
    /// An array texture declaration reads the records from @p first to @p end:
    /// the next sync gives those that are not array views one of that shape.
    /// Any thread.
    void reach_array_views(u64 first, u64 end);

    /// write(), with record k from @p value(k).
    template <typename Value>
    void write_each(Descriptor* first, usize count, const Value& value);

    /// Mark @p slots of group @p group written, for take_writes.
    void note_written(usize group, u64 slots);
    /// End every watch() taken so far.
    void end_watches();

    /// How many bits of the groups' misplaced_alpha are set.
    std::atomic<u32> misplaced_alpha_count{0};
    /// Whether any of @p count records from @p first has its bit set.
    [[nodiscard]] bool misplaces_alpha_in(u64 first, u64 count) const {
        if (misplaced_alpha_count.load(std::memory_order_relaxed) == 0u) return false;
        const u64 end = std::min<u64>(first + count, records.size());
        while (first < end) {
            const u64 run = std::min<u64>(64u - first % 64u, end - first);
            if ((slot_groups[first / 64u].misplaced_alpha.load(std::memory_order_relaxed) &
                 DescriptorSlotGroup::mask(first, run)) != 0u) {
                return true;
            }
            first += run;
        }
        return false;
    }
    /// Whether record @p slot has the bit of class @p index in `untextured`.
    [[nodiscard]] bool untextured_at(u64 slot, u32 index) const {
        return slot < records.size() &&
               ((slot_groups[slot / DescriptorSlotGroup::kSlots].untextured[index].load(
                     std::memory_order_relaxed) >> (slot % DescriptorSlotGroup::kSlots)) & 1u) != 0u;
    }
    /// Store @p count records from @p values at @p first (records of this
    /// heap; the values are not among them). Descriptor writes run under the
    /// shared frontend lock (d3d12_lock.hpp) on any thread, while a replay
    /// may be reading other slots, or this one for a list that does not use
    /// it: each slot is held while its record changes, then left for the
    /// next sync in its group's words.
    void write(Descriptor* first, const Descriptor* values, usize count);
    void write(Descriptor* record, const Descriptor& value) {
        write(record, &value, 1);
    }

private:
    /// Moves with the first write after a watch(): bit 0 says that a reader
    /// has watched the present value, and a write then adds one. Writers read
    /// it on every write and store to it only then, so between two syncs the
    /// recording threads share the line without passing it around.
    alignas(128) mutable std::atomic<u64> m_generation{0};
    std::atomic<u8> m_repeat_checks{0};
};

// -----------------------------------------------------------------------------
// Root signatures and pipelines
// -----------------------------------------------------------------------------

/// A root signature resolved for binding: every descriptor range carries its
/// absolute offset from the start of its table.
struct BindingRange {
    u32 type{0};  ///< D3D12_DESCRIPTOR_RANGE_TYPE
    u32 count{0};  ///< UINT_MAX = unbounded
    u32 base_register{0};
    u32 space{0};
    u32 flags{0};
    u32 table_offset{0};
    bool operator==(const BindingRange&) const = default;
};

struct BindingParameter {
    u32 type{0};  ///< D3D12_ROOT_PARAMETER_TYPE
    u32 visibility{0};
    std::vector<BindingRange> ranges;
    u32 shader_register{0};
    u32 space{0};
    u32 num_32bit_values{0};
    u32 flags{0};
    bool operator==(const BindingParameter&) const = default;
};

struct BindingSampler {
    SamplerState state{};
    u32 shader_register{0};
    u32 space{0};
    u32 visibility{0};
    bool operator==(const BindingSampler&) const = default;
};

struct RootLayout {
    u32 flags{0};
    u32 version{D3D_ROOT_SIGNATURE_VERSION_1_0};
    std::vector<BindingParameter> parameters;
    std::vector<BindingSampler> static_samplers;
    bool operator==(const RootLayout&) const = default;
};

struct RootSignature final : Object {
    RootSignature() : Object(Kind::RootSignature) {}
    /// FNV-1a of `blob`: CreateRootSignature of an identical blob returns
    /// this object again (measured, a05 pso "twice from one blob").
    u64 blob_hash{0};
    std::shared_ptr<const RootLayout> layout;
    std::vector<u8> blob;
    u32 node_mask{0};
};

struct PipelineState;

/// ID3D12StateObject (d3d12_state_object.cpp): a raytracing pipeline or a
/// collection, as its subobjects describe it, and for a pipeline the
/// megakernel it compiles to (graphics/shaders/dxil_raytracing.hpp).
/// The binding form of a bare serialized root signature (a DXIL library's
/// root-signature subobject), validated as CreateRootSignature validates a
/// blob; null with @p error set when it is refused (d3d12_pipeline.cpp).
[[nodiscard]] std::shared_ptr<const RootLayout> root_layout_from_part(const u8* part, usize size, u32& error);

/// Bytes 0..3 of a Vitreo shader identifier ("VRSI"); its index is at 8.
inline constexpr u32 kRtIdentifierMagic = 0x49535256u;

struct StateObject final : Object {
    StateObject() : Object(Kind::StateObject) {}
    ~StateObject() override;
    u32 type{0};
    u32 flags{0};
    struct Library {
        std::vector<u8> bytes;
        std::vector<std::pair<std::string, std::string>> exports;
    };
    std::vector<Library> libraries;
    std::vector<::vitreo::graphics::DxilRtProgramDesc::HitGroup> hit_groups;
    bool has_shader_config{false};
    u32 max_payload{0};
    u32 max_attributes{0};
    bool has_pipeline_config{false};
    u32 max_recursion{0};
    u32 pipeline_flags{0};
    std::shared_ptr<const RootLayout> global_root;
    bool has_global_root{false};
    /// Local root signature of each export (shader or hit group).
    std::map<std::string, std::shared_ptr<const RootLayout>> local_roots;
    /// Every export: its DXIL shader kind (hit groups: 0).
    std::map<std::string, u32> kinds;
    /// Identifier index of each raygen / miss / callable / hit group,
    /// unique device-wide and kept by AddToStateObject children.
    std::map<std::string, u32> indices;
    /// 32 bytes per index entry, in guest memory (GetShaderIdentifier).
    GuestAddr identifiers{0};
    usize identifier_bytes{0};
    std::map<std::string, u32> identifier_slot;
    /// Global root signature of each shader export.
    std::map<std::string, std::shared_ptr<const RootLayout>> global_roots;
    std::shared_ptr<PipelineState> kernel;
    /// The megakernel's local root descriptors (dxil_raytracing.hpp): by
    /// identifier index, (view array k, offset of the VA after the
    /// identifier) of each one its record carries; the arrays' kinds.
    std::map<u32, std::vector<std::pair<u32, u32>>> record_views;
    std::vector<::vitreo::graphics::DxilRtProgram::LocalView> local_views;
    u64 stack_size{0};
};

/// Register usage of one translated shader, per register class.
struct ShaderRegisters {
    u32 cbv_slots{0};
    u32 srv_slots{0};
    u32 sampler_slots{0};
    u32 uav_slots{0};
};

/// A shader's bytecode as a pipeline keeps it: packed, and one copy for every
/// holder of the same bytes (graphics/common/packed_bytes.hpp). It is read
/// when a draw needs a variant of the shader; reading unpacks a copy.
class SharedBytes {
public:
    SharedBytes() = default;
    SharedBytes(const std::vector<u8>& bytes)  // NOLINT: implicit by design
        : m_bytes(bytes.empty() ? nullptr
                                : ::vitreo::graphics::intern_packed(std::string_view(
                                      reinterpret_cast<const char*>(bytes.data()),
                                      bytes.size()))) {}
    /// Bytes that @p stored holds compressed.
    SharedBytes(const std::vector<u8>& bytes, const ::vitreo::graphics::StoredSlice& stored)
        : m_bytes(bytes.empty() ? nullptr
                                : ::vitreo::graphics::intern_packed(
                                      {reinterpret_cast<const char*>(bytes.data()), bytes.size()},
                                      stored)) {}
    operator std::vector<u8>() const {  // NOLINT: implicit by design
        return m_bytes ? m_bytes->bytes() : std::vector<u8>{};
    }
    [[nodiscard]] bool empty() const { return m_bytes == nullptr; }
    [[nodiscard]] usize size() const { return m_bytes ? m_bytes->size() : 0; }
    /// The copy held: equal bytes held at the same time are one copy.
    [[nodiscard]] const void* copy() const { return m_bytes.get(); }

private:
    std::shared_ptr<const ::vitreo::graphics::PackedBytes> m_bytes;
};

/// Translated MSL as a pipeline keeps it, held like SharedBytes. It is read
/// while the pipeline's backend compile runs and when a draw needs a new
/// variant.
class SharedText {
public:
    SharedText() = default;
    SharedText(const std::string& text)  // NOLINT: implicit by design
        : m_text(text.empty() ? nullptr : ::vitreo::graphics::intern_packed(text)) {}
    SharedText(std::string&& text)  // NOLINT: implicit by design
        : m_text(text.empty() ? nullptr
                              : ::vitreo::graphics::intern_packed(std::move(text))) {}
    /// Text that @p stored holds compressed.
    SharedText(std::string&& text, const ::vitreo::graphics::StoredSlice& stored)
        : m_text(text.empty()           ? nullptr
                 : stored.decoded != 0 ? ::vitreo::graphics::intern_packed(text, stored)
                                       : ::vitreo::graphics::intern_packed(std::move(text))) {}
    /// The text (unpacked now).
    [[nodiscard]] std::string str() const { return m_text ? m_text->str() : std::string(); }
    operator std::string() const { return str(); }  // NOLINT
    [[nodiscard]] bool empty() const { return m_text == nullptr; }
    [[nodiscard]] usize size() const { return m_text ? m_text->size() : 0; }
    friend bool operator==(const SharedText& a, const SharedText& b) {
        return a.m_text == b.m_text;
    }

private:
    std::shared_ptr<const ::vitreo::graphics::PackedBytes> m_text;
};

/// What a vertex program translated with DxbcTranslationOptions::vertex_direct
/// reads through its draw's record, in the record's order
/// (Replayer::bind_vertex_record).
struct VertexRecord {
    /// One element of the input layout.
    struct Stream {
        u32 slot{0};
        u32 offset{0};
        u32 bytes{0};
    };
    /// One typed buffer view: this descriptor from the first of
    /// CompiledShader::HeapWindow::segments[segment] on.
    struct View {
        u32 segment{0};
        u32 element{0};
        u32 class_index{0};  ///< typed_class_index
    };
    std::vector<Stream> streams;
    std::vector<View> views;
    [[nodiscard]] bool empty() const noexcept { return streams.empty() && views.empty(); }
};

struct CompiledShader {
    bool present{false};
    SharedText msl;
    VertexRecord vertex_record;
    ShaderRegisters registers{};
    ::vitreo::graphics::BackendMathMode math_mode{::vitreo::graphics::BackendMathMode::Fast};
    bool preserve_invariance{false};
    u32 threads_x{1};
    u32 threads_y{1};
    u32 threads_z{1};
    /// Vertex shader input signature (register, semantic, component type).
    struct Input {
        std::string semantic;
        u32 semantic_index{0};
        u32 register_num{0};
        u32 component_type{0};
        /// D3D_NAME of a system value (SV_VertexID ...); 0 for a semantic
        /// the input assembler must supply.
        u32 system_value{0};
    };
    std::vector<Input> inputs;
    /// Pixel shader: bit n set when it writes SV_Target n.
    u32 target_mask{0};
    /// It writes SV_RenderTargetArrayIndex (D3D_NAME 4) itself.
    bool writes_layer{false};
    bool reads_primitive_id{false};
    /// Pixel shader: each v#'s interpolation mode
    /// (DxbcTranslationResult::pixel_input_interpolation).
    std::array<u8, 32> input_interpolation{};
    /// Pixel shader: the v# registers GetAttributeAtVertex reads
    /// (DxbcTranslationResult::per_vertex_inputs).
    u32 per_vertex_inputs{0};
    /// Pixel shader: the SV_Barycentrics pass C delivers
    /// (DxbcTranslationResult::raster_barycentrics).
    u32 raster_barycentrics{0};
    /// Pixel shader: translated with RasterEmulationOptions::edges_in_buffer
    /// (its inputs and pass C's edge data exceed Metal's 124 components).
    bool raster_edges_in_buffer{false};
    SharedBytes bytecode;
    /// Every binding the shader declares (DXBC dcl_*), for the pipeline's
    /// root-signature coverage check.
    std::vector<::vitreo::graphics::DxbcBindingDeclaration> declarations;
    /// The first registers of space 0 among them, a bit each. The tables of a
    /// 5.0 shader have a slot for every register up to the highest.
    struct Declared {
        std::array<u64, 1> cbv{};
        std::array<u64, 2> srv{};
        std::array<u64, 1> uav{};
        bool any_uav{false};  ///< of any register and space
    } declared;
    void set_declarations(const std::vector<::vitreo::graphics::DxbcBindingDeclaration>& list);
    /// Parallel to `declarations`: for a constant buffer, the 32-bit values
    /// its RDEF variables span (what root constants bound to it must hold);
    /// 0 when unknown (reflection stripped) or not a constant buffer.
    std::vector<u32> cb_values;
    /// Shader model 5.1: the descriptor-table translation, whose slots are
    /// these runs of (space, register) per set (b#, t#, s#, u#); a 5.0
    /// shader's slot is its register in space 0.
    bool table_mode{false};
    struct Run {
        u32 space{0};
        u32 first_register{0};
        u32 count{0};
        u32 first_slot{0};
    };
    std::array<std::vector<Run>, 4> runs;
    /// table_mode: the CBV-table slot of the sampler-state records
    /// (DxbcTranslationOptions::sampler_state_buffer), ~0u when none.
    u32 sampler_state_slot{~0u};
    /// The slots of the side buffers below are ~0u too when the program
    /// declares the buffer but never reads it (drop_unread_side_slots).
    /// table_mode: CBV-table slots of the raw/structured view-size buffers
    /// (DxbcTranslationOptions::view_size_buffer), ~0u when the stage has
    /// no such SRVs or UAVs.
    u32 srv_view_size_slot{~0u};
    u32 uav_view_size_slot{~0u};
    /// table_mode: CBV-table slot of the constant-buffer vector counts
    /// (DxbcTranslationOptions::constant_buffer_limits), ~0u when the stage
    /// declares no constant buffers.
    u32 cbv_limit_slot{~0u};
    /// table_mode: the stage declares constant buffers. The replay finds
    /// their vector counts, which it reads itself (Replayer::window_bound),
    /// whether or not the program does.
    bool cbv_limits{false};
    /// CBV-table slots of the null-descriptor flags
    /// (DxbcTranslationOptions::null_descriptors), ~0u when the stage has
    /// no texture or typed-buffer views to query.
    u32 srv_null_slot{~0u};
    u32 uav_null_slot{~0u};
    /// table_mode: CBV-table slots of the typed-buffer element-bias buffers
    /// (DxbcTranslationOptions::typed_buffer_bias_buffer), ~0u when the
    /// stage declares no Buffer<T> or RWBuffer<T>.
    u32 srv_typed_bias_slot{~0u};
    u32 uav_typed_bias_slot{~0u};
    /// table_mode: the t#, u# and b# arrays that read the shader-visible
    /// CBV/SRV/UAV heap itself (resource binding tiers 2 and 3,
    /// DxbcTranslationOptions::heap_window) instead of a copy in their
    /// class's table: every unbounded one, every one longer than
    /// kHeapWindowMinArray, and the SM 6.6 heap-indexed ones. They are in
    /// no run; the replay binds the heap's argument buffer as descriptor set
    /// BACKEND_DESCRIPTOR_SET_HEAP_WINDOW, the params words (limit, then one
    /// base per segment) at CBV slot params_slot and the heap's side buffer
    /// at CBV slot side_slot.
    struct HeapWindow {
        /// One piece of a window array a root-signature range supplies:
        /// the base word holds the first heap slot of the table bound at
        /// root parameter `parameter`, plus `table_offset`. `parameter`
        /// kHeapStart: heap slot 0 (SM 6.6 ResourceDescriptorHeap).
        struct Segment {
            u32 parameter{0};
            u32 table_offset{0};
            u32 base_word{0};
            /// Number of elements the shader can read, or ~0u to the heap's end.
            u32 count{~0u};
            /// Exhaustive literal offsets for syncing a wide root-table
            /// segment. Empty means no proof. Shader addressing is unchanged.
            std::vector<u32> literal_offsets{};
            /// Possible offset residues modulo 4 for a wide root-table segment.
            /// All four bits set means the full suffix can be read.
            u8 residue_mask{0xf};
            std::optional<::vitreo::graphics::HeapWindowUpperBound> upper_bound;
            u32 largest_literal{0};
            /// Descriptors the root signature's range holds from the segment's
            /// first on, ~0u for an unbounded one: indexing past a range is
            /// undefined (DirectX-Specs, Resource Binding, "Out of Bounds
            /// Indexing").
            u32 range_left{~0u};
            ArrayViews views{};
            /// Declared as an array of array textures.
            bool array_texture{false};
        };
        static constexpr u32 kHeapStart = ~0u;
        bool present{false};
        /// A u# window: draws declare the heap's resources written.
        bool writes{false};
        u32 params_slot{~0u};
        u32 side_slot{~0u};
        /// Tiled status: the heap's buffer residency records (by the side
        /// record's id word) at this CBV slot. ~0u when absent.
        u32 residency_slot{~0u};
        /// The regions the shader reads: the heap's mirror keeps them.
        HeapWindowRegions regions{};
        /// Literal slots for direct resource heap accesses when every index is proven.
        std::optional<std::vector<u32>> direct_indices;
        std::vector<Segment> segments;
    };
    HeapWindow heap_window;
    /// The translation has typed UAV atomics (MSL 3.1 texture atomics; a
    /// view read as raw memory runs them on its buffer words).
    bool typed_uav_atomics{false};
    /// (descriptor set, first binding, count) of each float typed UAV range
    /// declared as a uint image for its atomics (DxbcTranslationOptions::
    /// typed_uav_uint_views): those slots take an R32_UINT view.
    std::vector<std::array<u32, 3>> uint_view_uavs;
    [[nodiscard]] bool uint_view_uav(u32 set, u32 slot) const {
        for (const auto& r : uint_view_uavs) {
            if (r[0] == set && slot >= r[1] && slot - r[1] < r[2]) return true;
        }
        return false;
    }
    /// (descriptor set, first binding, count; ~0u unbounded) of each SRV /
    /// UAV range the shader declared raw or structured (dcl_resource_raw
    /// 161, dcl_resource_structured 162, dcl_uav_raw 157,
    /// dcl_uav_structured 158): the translation reads those slots as
    /// buffer memory, so a typed buffer descriptor there is bound as its
    /// element bytes (Replayer::bind_view_buffer).
    std::vector<std::array<u32, 3>> buffer_view_ranges;
    [[nodiscard]] bool buffer_view_slot(u32 set, u32 slot) const {
        for (const auto& r : buffer_view_ranges) {
            if (r[0] == set && slot >= r[1] && slot - r[1] < r[2]) return true;
        }
        return false;
    }
    /// (descriptor set, first binding, count; ~0u unbounded) of each SRV /
    /// UAV table range declared as an array texture: its slots take a view of
    /// that type, whatever the descriptor's ViewDimension
    /// (graphics::kDescriptorHeapWindowArrayRegion says what it then reads).
    std::vector<std::array<u32, 3>> array_texture_ranges;
    [[nodiscard]] bool array_texture_slot(u32 set, u32 slot) const {
        for (const auto& r : array_texture_ranges) {
            if (r[0] == set && slot >= r[1] && slot - r[1] < r[2]) return true;
        }
        return false;
    }
    /// Tiled resources tier 2 (DxbcTranslationOptions::tiled_status), set
    /// when the shader uses a status instruction: SRV-table slot of t# slot
    /// k's residency companion is srv_companion_base + k and of u# slot k's
    /// uav_companion_base + k; sampler-table slot of s# slot k's status
    /// twin is status_sampler_base + k; CBV-table slots of the buffer
    /// residency records. ~0u when absent.
    bool tiled_status{false};
    u32 srv_companion_base{~0u};
    u32 uav_companion_base{~0u};
    u32 status_sampler_base{~0u};
    /// The s# slots that have a status twin (the real sampler slots).
    u32 status_sampler_count{0};
    u32 srv_residency_slot{~0u};
    u32 uav_residency_slot{~0u};
    /// The declared D3D10_SB_RESOURCE_DIMENSION of each SRV / UAV table
    /// slot (0 where none): the shape of a companion slot's texture.
    std::vector<u8> srv_slot_dimension;
    std::vector<u8> uav_slot_dimension;
    /// 1 for each SRV table slot declared as a RaytracingAccelerationStructure
    /// (dxbc_vitreo_ext.hpp kOpDclAccelerationStructure).
    std::vector<u8> srv_slot_acceleration;
    /// A raytracing megakernel's reserved bindings (space
    /// graphics::kDxilRtSpace): the shader tables (what 0..3), the dispatch
    /// constants (4), the blob of each element of an acceleration-structure
    /// range (5: `count` elements from SRV slot `as_slot`), a local view
    /// array (6: array `as_slot`, `count` elements), the local translation
    /// buffer (7) and a local static sampler (8: rt_samplers[as_slot]).
    struct RtReserved {
        u32 set{0};
        u32 slot{0};
        u32 what{0};
        u32 as_slot{0};
        u32 count{1};
    };
    std::vector<RtReserved> rt_reserved;
    /// The local static samplers of a megakernel (what 8).
    std::vector<SamplerState> rt_samplers;
    /// imm_atomic_alloc / imm_atomic_consume, in binding order. Entry k is
    /// descriptor set SPIRV_UAV_COUNTER_DESCRIPTOR_SET binding k and names
    /// u# `uav_counter_registers[k]` in `uav_counter_spaces[k]`. Empty when
    /// the shader does not move a counter.
    std::vector<u32> uav_counter_registers;
    std::vector<u32> uav_counter_spaces;
    /// A vertex capture (Frontend::capture_vertex_shader): the o# registers
    /// of one record, in order.
    std::vector<u32> capture_registers;
    /// The table slot of (@p set, @p space, @p reg); ~0u when the shader
    /// does not declare it.
    [[nodiscard]] u32 slot_of(u32 set, u32 space, u32 reg) const {
        if (!table_mode) return space == 0 ? reg : ~0u;
        for (const Run& run : runs[set]) {
            if (run.space == space && reg >= run.first_register &&
                reg - run.first_register < run.count) {
                return run.first_slot + (reg - run.first_register);
            }
        }
        return ~0u;
    }
};

/// One translated stage as a pipeline holds it: immutable, and shared by the
/// pipelines made from the same bytecode, root signature and translation
/// options (Frontend::shared_shader). A stage the pipeline does not have is
/// one empty record, so a reader never tests for null.
class ShaderRef {
public:
    ShaderRef() = default;
    /// A record of this pipeline's own.
    ShaderRef(CompiledShader shader)  // NOLINT: implicit by design
        : ShaderRef(std::make_shared<const CompiledShader>(std::move(shader))) {}
    ShaderRef(std::shared_ptr<const CompiledShader> shader)  // NOLINT
        : m_shader(shader ? std::move(shader) : none()) {}
    ShaderRef(const ShaderRef&) = default;
    ShaderRef& operator=(const ShaderRef&) = default;
    ShaderRef(ShaderRef&& other) noexcept
        : m_shader(std::exchange(other.m_shader, none())) {}
    ShaderRef& operator=(ShaderRef&& other) noexcept {
        m_shader = std::exchange(other.m_shader, none());
        return *this;
    }
    ~ShaderRef() = default;
    const CompiledShader* operator->() const { return m_shader.get(); }
    const CompiledShader& operator*() const { return *m_shader; }
    operator const CompiledShader&() const { return *m_shader; }  // NOLINT

private:
    static const CompiledShader NONE;
    /// Points at NONE and owns nothing.
    static std::shared_ptr<const CompiledShader> none() noexcept {
        return {std::shared_ptr<const CompiledShader>{}, &NONE};
    }
    std::shared_ptr<const CompiledShader> m_shader{none()};
};

/// State few pipelines have: allocated when it is first written, a default
/// value until then.
template <typename T>
class Rare {
public:
    const T& operator*() const { return m_value ? *m_value : none(); }
    const T* operator->() const { return &**this; }
    operator const T&() const { return **this; }  // NOLINT: implicit by design
    [[nodiscard]] T& own() {
        if (!m_value) m_value = std::make_unique<T>();
        return *m_value;
    }

private:
    static const T& none() {
        static const T value{};
        return value;
    }
    std::unique_ptr<T> m_value;
};

/// A map or set few pipelines put anything in: one pointer until then.
template <typename Map>
class RareMap {
public:
    using key_type = typename Map::key_type;
    [[nodiscard]] auto find(const key_type& key) const { return map().find(key); }
    [[nodiscard]] auto end() const { return map().end(); }
    [[nodiscard]] bool contains(const key_type& key) const { return map().contains(key); }
    [[nodiscard]] bool empty() const { return map().empty(); }
    [[nodiscard]] usize size() const { return map().size(); }
    template <typename... Args>
    auto emplace(Args&&... args) { return own().emplace(std::forward<Args>(args)...); }
    auto insert(key_type key) { return own().insert(std::move(key)); }
    auto& operator[](const key_type& key) { return own()[key]; }
    void clear() { m_map.reset(); }

private:
    /// Only read while m_map is null.
    [[nodiscard]] const Map& map() const {
        static const Map none;
        return m_map ? *m_map : none;
    }
    Map& own() {
        if (!m_map) m_map = std::make_unique<Map>();
        return *m_map;
    }
    std::unique_ptr<Map> m_map;
};

/// D3D12_INPUT_ELEMENT_DESC as the PSO holds it.
struct InputElement {
    std::string semantic;
    u32 semantic_index{0};
    u32 format{0};
    u32 input_slot{0};
    u32 aligned_offset{0};
    u32 slot_class{0};
    u32 step_rate{0};
    bool operator==(const InputElement&) const = default;
};

/// A pipeline's input layout: a list that is never written once it is set. A
/// program's pipelines use a few layouts between them, and share those.
class InputLayout {
public:
    [[nodiscard]] auto begin() const { return list().begin(); }
    [[nodiscard]] auto end() const { return list().end(); }
    [[nodiscard]] bool empty() const { return list().empty(); }
    [[nodiscard]] usize size() const { return list().size(); }
    operator const std::vector<InputElement>&() const { return list(); }  // NOLINT
    void set(std::vector<InputElement> elements);
    /// Like set(), but takes the list of a pipeline that has an equal one.
    void share(std::vector<InputElement> elements);

private:
    [[nodiscard]] const std::vector<InputElement>& list() const {
        static const std::vector<InputElement> none;
        return m_list ? *m_list : none;
    }
    std::shared_ptr<const std::vector<InputElement>> m_list;
};

/// Each is a small enumeration on Windows. A larger value is kept as 255,
/// which none of them has.
struct RenderTargetBlend {
    bool blend_enable{false};
    bool logic_op_enable{false};
    u8 src_blend{0}, dest_blend{0}, blend_op{0};
    u8 src_blend_alpha{0}, dest_blend_alpha{0}, blend_op_alpha{0};
    u8 logic_op{0};
    u8 write_mask{0};
};

struct GraphicsState {
    bool alpha_to_coverage{false};
    bool independent_blend{false};
    std::array<RenderTargetBlend, 8> blend{};
    u32 sample_mask{0};
    // D3D12_RASTERIZER_DESC
    u32 fill_mode{0};
    u32 cull_mode{0};
    bool front_ccw{false};
    /// D3D12_RASTERIZER_DESC INT DepthBias; DESC1/2 carry a FLOAT.
    float depth_bias{0.0f};
    float depth_bias_clamp{0.0f};
    float slope_scaled_depth_bias{0.0f};
    bool depth_clip{true};
    bool multisample{false};
    /// D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW (RASTERIZER2):
    /// quadrilateral lines 1.0 wide instead of 1.4.
    bool narrow_quad_line{false};
    bool antialiased_line{false};
    u32 forced_sample_count{0};
    u32 conservative{0};
    // D3D12_DEPTH_STENCIL_DESC1
    bool depth_enable{false};
    u32 depth_write_mask{0};
    u32 depth_func{0};
    bool stencil_enable{false};
    u8 stencil_read_mask{0xFF};
    u8 stencil_write_mask{0xFF};
    struct StencilFace {
        u32 fail{0}, depth_fail{0}, pass{0}, func{0};
    } front{}, back{};
    bool depth_bounds_test{false};
    InputLayout input_layout;
    u32 strip_cut{0};
    u32 topology_type{0};
    u32 num_render_targets{0};
    std::array<u32, 8> rtv_formats{};
    u32 dsv_format{0};
    u32 sample_count{1};
    u32 sample_quality{0};
    /// Backend vertex stream of each D3D12 input slot (0xFF: not read).
    std::array<u8, 32> slot_stream{};
    std::array<u8, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> stream_slot{};
    u32 stream_count{0};
    /// The layout reads more slots than Metal has vertex buffer indices:
    /// every draw fetches through the vertex-pull table (stream s = slot s).
    bool vertex_pulling{false};
};

/// One D3D12_SO_DECLARATION_ENTRY after it has been checked against the
/// producing shader. `output_register` is the o# the repack reads;
/// `dst_dword` is where those components sit in the output vertex.
struct StreamOutputEntry {
    u32 stream{0};
    u32 slot{0};
    u32 start_component{0};
    u32 component_count{0};
    u32 dst_dword{0};
    u32 output_register{0};
    bool gap{false};
};

/// D3D12_STREAM_OUTPUT_DESC kept by the pipeline. `registers` is the
/// producing stage's output registers in the capture/expansion record
/// order (ascending o#). `stream_slots[s]` is the buffers stream s writes.
struct StreamOutput {
    bool active{false};
    std::vector<StreamOutputEntry> entries;
    std::array<u32, D3D12_SO_BUFFER_SLOT_COUNT> strides{};
    std::array<u32, D3D12_SO_STREAM_COUNT> stream_slots{};
    u32 rasterized_stream{0};
    std::vector<u32> registers;
};

/// A pipeline's Metal compile, run after CreatePipelineState has returned.
/// Learn (ID3D12Device::CreateGraphicsPipelineState / CreateComputePipelineState)
/// promises a pipeline the caller can bind; it says nothing of when the
/// driver's own compile runs, and engines create thousands of pipelines on
/// worker threads while their render thread draws a loading screen. The
/// description is validated and every shader translated (each refusal
/// returned) before the call returns; only the backend compile of the
/// translated MSL waits here, on Frontend's build pool, and the first
/// draw or dispatch that needs it runs it at once (or waits for the worker
/// already running it). Frontend::ensure_backend_built.
///
/// A pipeline created on its own, not among thousands, is compiled when the
/// call returns, as on Windows (BuildPool::finish_at_creation): an engine
/// that streams pipelines in on a worker draws with one as soon as its
/// creation has returned, and the frame would wait for the compile instead.
struct DeferredPipelineBuild {
    enum class State : u8 { Queued, Running, Done };
    std::mutex mutex;
    diagnostics::wait_trace::Condition<std::condition_variable> done{
        diagnostics::wait_trace::Kind::D3d12Queue};
    /// Changed under `mutex`.
    std::atomic<State> state{State::Queued};
    /// state == Done, read without the mutex on every draw.
    std::atomic<bool> finished{false};
    /// The thread that runs it, while it is Running. A frame that needs the
    /// pipeline raises it.
    ::vitreo::graphics::LentPriority work;
    /// When it became Running.
    std::chrono::steady_clock::time_point started{};
    /// How long it ran, once Done.
    std::chrono::steady_clock::duration took{};
    /// `mutex` held: the calling thread runs it now.
    void start() {
        state = State::Running;
        started = std::chrono::steady_clock::now();
        work.begin();
    }
    /// Waits, @p lock holding `mutex`, until the build is Done; the thread
    /// that runs it is raised meanwhile. For a pipeline a list has bound: the
    /// build of another may go back to Queued (Frontend::store_libraries).
    void wait_done(std::unique_lock<std::mutex>& lock);
    /// The same until no thread runs it: it is Done, or still Queued.
    void wait_not_running(std::unique_lock<std::mutex>& lock);
    const std::chrono::steady_clock::time_point created{std::chrono::steady_clock::now()};
};

struct PipelineState final : Object {
    PipelineState() : Object(Kind::PipelineState) {
        ::vitreo::graphics::frame_profile::adjust_live("psos", 1);
    }
    /// Translated text and bytecode counted into live{pso-text-KB}.
    u64 counted_text_kb{0};
    /// Cancels a queued backend build, or waits for a running one: a pool
    /// worker reads this pipeline until its build is Done.
    ~PipelineState() override;
    /// The backend compile still to run (null once none is pending or the
    /// pipeline was built synchronously).
    std::shared_ptr<DeferredPipelineBuild> deferred;
    /// What GetCachedBlob hands out and a CachedPSO must match: a digest of
    /// the description the pipeline was created from.
    u64 cache_digest{0};
    /// A command list has bound the pipeline (Frontend::note_pipeline_use).
    /// Set under deferred->mutex.
    std::atomic<bool> used{false};
    /// kUse* bits, kept by the first note_pipeline_use: what they say is read
    /// off every shader's declarations, and a list binds a pipeline per draw.
    std::atomic<u8> graphics_use{0};
    static constexpr u8 kUseKnown = 1;
    static constexpr u8 kUseWrites = 2;          ///< pipeline_writes_from_graphics
    static constexpr u8 kUseVertexTextures = 4;  ///< pipeline_reads_vertex_textures
    /// Names the pixel shader (or the only one) for BuildPool::shader_used.
    u64 main_shader{0};
    /// Created on its own, not in a precache: likely drawn with at once.
    bool keep_draw_pipelines{false};
    /// The pipelines of this process with keep_draw_pipelines that no list
    /// has bound.
    static inline std::atomic<u32> kept_unused{0};
    /// The build kept the Metal pipelines it made for the draws. It releases
    /// them while no list has bound the pipeline: a game creates tens of
    /// thousands it never draws, ~150 KB each. The first list that binds it
    /// has them formed again, from compiled functions, before it runs.
    bool draw_pipelines_kept{false};
    bool compute{false};
    /// Made by ID3D12Device2::CreatePipelineState (a stream): a pipeline
    /// library keeps the two paths apart (a11 library: a stream-made PSO
    /// does not load through LoadComputePipeline, nor a desc-made one
    /// through LoadPipeline).
    bool from_stream{false};
    std::shared_ptr<const RootLayout> root;
    ShaderRef vs, ps, cs;
    GraphicsState graphics{};
    u32 flags{0};
    u32 node_mask{0};
    /// Backend render pipelines by the vertex strides bound at draw time
    /// (D3D12 strides are dynamic; Metal bakes them into the pipeline).
    RareMap<std::unordered_map<u64, std::unique_ptr<::vitreo::graphics::BackendPipeline>>>
        variants;
    /// The plain draws' render pipeline with strides from the draw (built at
    /// creation, Frontend::precompile_draw_functions; null where the backend
    /// has no dynamic strides), and the input streams it reads (bit s). A
    /// draw binding one of those with a stride that is no multiple of 4 uses
    /// `variants`.
    std::unique_ptr<::vitreo::graphics::BackendPipeline> dynamic_variant;
    /// precompile_draw_functions built (and released) the dynamic-stride
    /// pipeline: the first draw builds it again from Metal's caches.
    bool dynamic_warm{false};
    /// What Frontend::pipeline_variant has made, for draws to read without
    /// its lock: `dynamic_variant`, and the entries of `variants` and
    /// `statistics_variants` (null: refused). Only ever added to, under
    /// Frontend::variant_mutex.
    struct ReadyVariant {
        u64 key;
        bool statistics;
        ::vitreo::graphics::BackendPipeline* pipeline;
        const ReadyVariant* next;
    };
    std::atomic<::vitreo::graphics::BackendPipeline*> ready_dynamic{nullptr};
    std::atomic<const ReadyVariant*> ready_variants{nullptr};
    std::list<ReadyVariant> ready_storage;
    /// The vertex shader for an input layout whose formats need a conversion
    /// (make_render_variant): the layout is the pipeline's own, so there is
    /// one. Translated by precompile_draw_functions, or by the first draw.
    SharedText converted_vs_msl;
    VertexRecord converted_vs_record;
    /// This is another pipeline's `general_vertex`.
    bool general_program{false};
    /// The same pipeline with vertex programs that take any view and stream,
    /// for the draws whose own do not fit the record that `vs`,
    /// `converted_vs_msl` and `native_instance_msl` read
    /// (Frontend::general_vertex_pipeline). Made by the first such draw, or
    /// ahead of it when an earlier run had one.
    std::unique_ptr<PipelineState> general_vertex;
    std::atomic<PipelineState*> ready_general_vertex{nullptr};
    u32 dynamic_stream_mask{0};
    std::unique_ptr<::vitreo::graphics::BackendComputePipeline> compute_pipeline;
    /// Vertex shader translated with capture_vertex_outputs_to_buffer: the
    /// input records a lowered geometry or hull kernel reads. Not present
    /// when this pipeline has neither stage.
    ShaderRef capture;
    /// Vertex-capture pipelines by strides; a null entry is one the backend
    /// or the translator refused (not tried again at every draw).
    RareMap<std::unordered_map<u64, std::unique_ptr<::vitreo::graphics::BackendPipeline>>>
        capture_variants;
    /// passthrough_variant slots whose build was refused (same reason).
    RareMap<std::unordered_set<const void*>> refused_variant_slots;
    /// Geometry shader lowered to a compute expansion plus the pass-through
    /// vertex shader that rasterizes it (the D3D11 three-pass path).
    struct GeometryProgram {
        bool active{false};
        ShaderRef kernel;
        SharedText passthrough_msl;
        u32 input_primitive{0};
        u32 output_topology{0};
        u32 max_output_vertices{0};
        u32 instance_count{1};
        u32 stream_mask{1};
        u32 output_record_vec4s{0};
        u32 vertices_per_invocation{0};
        std::shared_ptr<::vitreo::graphics::BackendComputePipeline> pipeline;
        std::unique_ptr<::vitreo::graphics::BackendPipeline> passthrough;
    } geometry;
    /// Hull and domain shaders lowered to the software tessellator
    /// (emulate_tessellation + domain_to_compute).
    struct TessellationProgram {
        bool active{false};
        ShaderRef hull;
        ShaderRef domain_stage;
        SharedText passthrough_msl;
        /// SV_CullDistance: the pass-through is drawn non-indexed over the
        /// tessellator's index list, bound at its t1 (passthrough_for).
        bool passthrough_through_index_list{false};
        u32 tess_domain{0};
        u32 partitioning{0};
        u32 output_primitive{0};
        u32 input_control_points{0};
        u32 output_control_points{0};
        float max_tess_factor{64.f};
        /// The most points and indexes one patch can make at that factor
        /// (tess::tess_patch_bound, which runs the tessellator: kept here
        /// because every draw is sized by it).
        u32 patch_points{0};
        u32 patch_indices{0};
        u32 cp_record_vec4s{1};
        u32 pc_record_vec4s{1};
        std::vector<u32> domain_records;
        std::shared_ptr<::vitreo::graphics::BackendComputePipeline> hull_pipeline;
        std::shared_ptr<::vitreo::graphics::BackendComputePipeline> domain_pipeline;
        std::unique_ptr<::vitreo::graphics::BackendPipeline> passthrough;
    } tessellation;
    StreamOutput stream_output;
    /// A mesh shader pipeline (DirectX-Specs "Mesh Shader";
    /// d3d12_pipeline_mesh.cpp): the amplification and mesh shaders, what
    /// the mesh shader stages for the pixel shader, and the Metal object +
    /// mesh pipeline built at creation.
    struct MeshProgram {
        bool active{false};
        ShaderRef as;
        ShaderRef ms;
        Rare<::vitreo::graphics::MeshStageLayout> ms_layout;
        Rare<::vitreo::graphics::MeshStageLayout> as_layout;
        u32 payload_words{0};
        std::unique_ptr<::vitreo::graphics::BackendPipeline> pipeline;
        /// The PIPELINE_STATISTICS variant (Frontend::mesh_statistics_pipeline):
        /// both shaders count into a record, the pixel shader is the
        /// counting one.
        std::unique_ptr<::vitreo::graphics::BackendPipeline> statistics_pipeline;
        bool statistics_tried{false};
        /// ViewInstancingTier 3 (Frontend::mesh_view_pipeline), by
        /// MeshViewPipeline kind and [statistics]; tried once each.
        struct ViewPipelines {
            std::array<std::array<std::unique_ptr<::vitreo::graphics::BackendPipeline>, 2>, 5> made;
            std::array<std::array<bool, 2>, 5> tried{};
        };
        Rare<ViewPipelines> view_pipelines;
    } mesh;
    /// PIPELINE_STATISTICS variants, built while a statistics query is open
    /// (Frontend::statistics_variant): the vertex shader also writes its
    /// outputs draw-relative into the draw's capture buffer (the clipper's
    /// input, CPrimitives) and the pixel shader counts PSInvocations into
    /// the interval's record. Keyed like `variants`.
    RareMap<std::unordered_map<u64, std::unique_ptr<::vitreo::graphics::BackendPipeline>>>
        statistics_variants;
    /// The vertex shader's captured registers in record order, and where
    /// SV_Position / SV_ClipDistance sit among them (invalid: CPrimitives
    /// cannot be counted for this pipeline).
    std::vector<u32> statistics_capture_registers;
    Rare<::vitreo::graphics::StatsClipLayout> statistics_clip;
    /// The pixel shader translated with count_pixel_invocations
    /// (Frontend::statistics_fragment); statistics_pixels false when that
    /// translation failed and PSInvocations cannot be counted.
    SharedText statistics_fragment_msl;
    bool statistics_fragment_tried{false};
    bool statistics_pixels{false};
    /// Pass-through pipelines with the counting pixel shader.
    std::unique_ptr<::vitreo::graphics::BackendPipeline> geometry_statistics_passthrough;
    std::unique_ptr<::vitreo::graphics::BackendPipeline> domain_statistics_passthrough;
    /// The geometry shader's (and, without one, the domain shader's) clip
    /// layout per stream, over its expansion records.
    Rare<std::array<::vitreo::graphics::StatsClipLayout, 4>> lowered_clip;
    /// Target-independent or conservative rasterization
    /// (graphics/shaders/raster_emulation.hpp): the pixel shader was
    /// translated for it, and every draw goes through a vertex capture (or
    /// the lowered stages) to the raster pass C -- `vertex_msl` for a
    /// pipeline with no geometry or tessellation stage, else the
    /// geometry / tessellation program's passthrough_msl.
    /// A vertex shader writing SV_CullDistance with no geometry or
    /// tessellation stage after it (Metal has no cull distances): every draw
    /// captures the vertex shader's outputs and draws them through
    /// `vertex_msl`, a pass C that reads each primitive's records through
    /// the assembled record ids and discards a primitive whose cull distance
    /// is negative at all its vertices (D3D11.3 15.4.2).
    struct VertexCullProgram {
        bool active{false};
        SharedText vertex_msl;
        std::unique_ptr<::vitreo::graphics::BackendPipeline> pipeline;
        /// The draw culls in the vertex stage itself
        /// (DxbcTranslationOptions::vertex_cull_corner_vertices), for list
        /// topologies: keyed by vertices per primitive (the shader pulls
        /// its inputs at the table's strides); `corner_refused` once the
        /// translation or pipeline fails, which leaves the capture path.
        RareMap<std::unordered_map<u64, std::unique_ptr<::vitreo::graphics::BackendPipeline>>>
            corner_variants;
        std::atomic<bool> corner_refused{false};
        /// The per-corner vertex shader, translated by the pipeline's
        /// background build (precompile_draw_functions) for
        /// `corner_msl_vertices`-vertex primitives, so a first draw only
        /// forms the Metal pipeline from compiled functions.
        SharedText corner_msl;
        SharedText peer_cull_msl;
        SharedText padded_peer_cull_msl;
        std::atomic<bool> peer_cull_active{false};
        u32 corner_msl_vertices{0};
        std::atomic<bool> instance_invariant{false};
        bool native_instance_refused{false};
        std::unique_ptr<::vitreo::graphics::BackendPipeline> native_instance_pipeline;
        SharedText native_instance_msl;
        VertexRecord native_instance_record;
        std::unique_ptr<::vitreo::graphics::BackendPipeline> instance_prepass_pipeline;
        std::unique_ptr<::vitreo::graphics::BackendPipeline> instance_flags_pipeline;
        SharedText instance_prepass_msl;
        SharedText instance_flags_msl;
        bool instance_prepass_refused{false};
        std::unique_ptr<::vitreo::graphics::BackendPipeline> instance_args_pipeline;
        std::unique_ptr<::vitreo::graphics::BackendPipeline> instance_survivor_pipeline;
        SharedText instance_args_msl;
        SharedText instance_survivor_msl;
        bool instance_indirect_refused{false};
        /// The cull index pass (Frontend::cull_index_variant) and its
        /// vertex shader; `index_refused` once either fails, which keeps
        /// the per-corner draw.
        std::unique_ptr<::vitreo::graphics::BackendPipeline> index_pipeline;
        SharedText index_msl;
        std::atomic<bool> index_refused{false};
        /// The instanced index pass's draw (Frontend::cull_decode_variant).
        std::unique_ptr<::vitreo::graphics::BackendPipeline> decode_pipeline;
        SharedText decode_msl;
        std::atomic<bool> decode_refused{false};
        /// The variants above a draw has asked for (ready_cull_variant), for
        /// later draws to read without the variant lock. Kept in
        /// `ready_storage`.
        std::atomic<const ReadyVariant*> ready{nullptr};
    } vertex_cull;
    struct RasterProgram {
        bool active{false};
        ::vitreo::graphics::RasterEmulationOptions ps{};
        SharedText vertex_msl;
        std::unique_ptr<::vitreo::graphics::BackendPipeline> pipeline;
        /// Pass C with the counting pixel shader (statistics_fragment), per
        /// pass-C pipeline slot it stands in for, while a
        /// PIPELINE_STATISTICS query is open.
        RareMap<std::map<const void*, std::unique_ptr<::vitreo::graphics::BackendPipeline>>>
            statistics;
        /// Where SV_Position / SV_ClipDistance sit in the vertex capture's
        /// records (capture_registers), for the clipper counts of a draw of
        /// the vertex shader's own triangles; invalid without SV_Position.
        Rare<::vitreo::graphics::StatsClipLayout> clip;
        /// The rasterized primitive pass C draws (RasterPrimitive), set by the
        /// lowering; the pixel shader is translated again when it differs
        /// from ps.primitive.
        ::vitreo::graphics::RasterPrimitive primitive{::vitreo::graphics::RasterPrimitive::Triangle};
        /// ps.edges_in_buffer: each pass-C vertex MSL's edge kernel
        /// (generate_raster_emulation_edge_kernel_msl), and its pipeline.
        RareMap<std::unordered_map<std::string, std::string>> edge_kernel_msl;
        RareMap<std::unordered_map<std::string, std::shared_ptr<::vitreo::graphics::BackendComputePipeline>>>
            edge_kernels;
    } raster;
    /// GetAttributeAtVertex (CompiledShader::per_vertex_inputs) with no
    /// geometry, tessellation or raster-emulation stage: every draw captures
    /// the vertex shader and draws this pass-through over the assembled
    /// triangles' record ids (gs_passthrough.hpp, per_vertex_registers).
    SharedText per_vertex_msl;
    std::unique_ptr<::vitreo::graphics::BackendPipeline> per_vertex_pipeline;
    /// The same with the counting pixel shader (PIPELINE_STATISTICS).
    std::unique_ptr<::vitreo::graphics::BackendPipeline> per_vertex_statistics_pipeline;
    /// An adjacency topology with no geometry shader (Frontend::
    /// ensure_vertex_replay, built at the first such draw): the vertex
    /// capture's pass-through over the non-adjacent vertices' record ids.
    SharedText adjacency_msl;
    std::unique_ptr<::vitreo::graphics::BackendPipeline> adjacency_pipeline;
    std::unique_ptr<::vitreo::graphics::BackendPipeline> adjacency_statistics_pipeline;
    bool adjacency_tried{false};
    /// Vertices of its primitive: 1 point, 2 line, 3 triangle.
    u32 per_vertex_primitive{0};
    /// View instancing (D3D12_VIEW_INSTANCING_DESC; DirectX-Specs "View
    /// Instancing"): 0 when disabled, else the view count (1..4). Draws
    /// loop over the views (ViewInstancingTier 2, draw-level looping).
    u32 view_instance_count{0};
    u32 view_instancing_flags{0};
    /// Each view's (ViewportArrayIndex, RenderTargetArrayIndex).
    std::array<std::pair<u32, u32>, 4> view_locations{};
    /// The SV_ViewID this pipeline's shaders were translated with.
    u32 view_id{0};
    /// Views 1..count-1 (view 0 is this pipeline).
    std::array<std::unique_ptr<PipelineState>, 4> views;
    /// ViewInstancingTier 3 (DirectX-Specs "View Instancing": "the
    /// implementation of view instancing always occurs at the first shader
    /// stage that references SV_ViewID", or the rasterizer): where the
    /// per-view work starts (kViLoop: the whole draw per view). Views share
    /// the value of view 0.
    u32 vi_first{0};
};

/// Frontend::mesh_view_pipeline kinds.
inline constexpr u32 kMeshViewAsCapture = 0;     ///< AS capture-only (+ MS, PS)
inline constexpr u32 kMeshViewStub = 1;          ///< AS replay + this MS + PS
inline constexpr u32 kMeshViewStubCapture = 2;   ///< AS replay (base) + MS capture + PS
inline constexpr u32 kMeshViewMsCapture = 3;     ///< MS capture + PS (no AS)
inline constexpr u32 kMeshViewReplay = 4;        ///< MS output replay + PS

/// PipelineState::vi_first: the first stage that runs once per view.
inline constexpr u32 kViLoop = 0;        ///< not instanced, or the VS / AS
inline constexpr u32 kViHull = 1;        ///< VS once; HS.. per view
inline constexpr u32 kViDomain = 2;      ///< VS, HS, tessellator once
inline constexpr u32 kViGeometry = 3;    ///< VS (, HS, DS) once
inline constexpr u32 kViRaster = 4;      ///< every shader before the PS once
inline constexpr u32 kViMesh = 5;        ///< AS once; MS.. per view
inline constexpr u32 kViMeshRaster = 6;  ///< AS and MS once

/// What one PIPELINE_STATISTICS[1] or SO_STATISTICS_STREAMn query counted
/// between its BeginQuery and EndQuery: the CPU's share (counter order of
/// D3D12_QUERY_DATA_PIPELINE_STATISTICS1), the GPU records the draws added
/// to (graphics/shaders/pipeline_stats.hpp, STATS_RECORD_WORDS each), the
/// argument blocks of indirect dispatches, and the stream-output records
/// (graphics::SO_STATS_WORDS each). Read once the GPU work has completed.
struct StatisticsResult {
    u32 type{0};
    std::array<u64, 14> cpu{};
    std::vector<std::shared_ptr<::vitreo::graphics::BackendBuffer>> records;
    struct DispatchArguments {
        std::shared_ptr<::vitreo::graphics::BackendBuffer> arguments;
        u64 threads_per_group{0};
    };
    std::vector<DispatchArguments> dispatch_arguments;
    /// Mesh draws' records (graphics/shaders/mesh_stage.hpp kMeshStatWords).
    /// With rasterization disabled (no pixel shader, depth and stencil
    /// off) nothing reaches the clipper: `clipper` false.
    struct MeshRecord {
        std::shared_ptr<::vitreo::graphics::BackendBuffer> record;
        bool clipper{true};
    };
    std::vector<MeshRecord> mesh_records;
    std::vector<std::shared_ptr<::vitreo::graphics::BackendBuffer>> so_records;
    /// Bit c: counter c could not be counted (named once when it was set).
    u32 unmeasured{0};
};

struct QueryHeap final : Object {
    QueryHeap() : Object(Kind::QueryHeap) {}
    u32 type{0};
    u32 count{0};
    u32 node_mask{0};
    /// What the last EndQuery of each index left, replaced when a later
    /// execution ends it again (a resolve reads whatever is there then).
    struct Slot {
        std::shared_ptr<::vitreo::graphics::GpuOcclusionCounter> occlusion;
        std::shared_ptr<::vitreo::graphics::GpuTimestamp> timestamp;
        std::shared_ptr<const StatisticsResult> statistics;
    };
    std::vector<Slot> slots;
};

struct CommandSignature final : Object {
    CommandSignature() : Object(Kind::CommandSignature) {}
    u32 byte_stride{0};
    /// Packed argument bytes, excluding inter-command stride padding.
    u32 command_bytes{0};
    u32 node_mask{0};
    struct Argument {
        u32 type{0};
        u32 slot{0};
        u32 root_index{0};
        u32 dest_offset{0};
        u32 num_values{0};
    };
    std::vector<Argument> arguments;
    GuestAddr root_signature{0};
    /// The root signature's layout (null when no argument changes one).
    std::shared_ptr<const RootLayout> root;
};

// -----------------------------------------------------------------------------
// Command lists
// -----------------------------------------------------------------------------

struct VertexBufferView {
    u64 va{0};
    u32 size{0};
    u32 stride{0};
};

struct Viewport {
    float x{0}, y{0}, width{0}, height{0}, min_depth{0}, max_depth{0};
};

struct Rect {
    i32 left{0}, top{0}, right{0}, bottom{0};
};

/// D3D12_TEXTURE_COPY_LOCATION.
struct CopyLocation {
    GuestAddr resource{0};
    u64 serial{0};
    u32 type{0};
    u32 subresource{0};
    u64 offset{0};
    u32 format{0};
    u32 width{0}, height{0}, depth{0}, row_pitch{0};
};

struct Recording;
struct CloseTranslation;
struct CloseJob;

namespace cmd {
struct SetPipelineState { GuestAddr pso; u64 serial; };
struct SetRootSignature { bool compute; GuestAddr root; u64 serial; };
struct SetDescriptorHeaps { std::array<GuestAddr, 2> heaps; std::array<u64, 2> serials; };
struct SetRootTable { bool compute; u32 index; u64 handle; };
/// `values` lives in the Recording's root_constants arena (RecordingArena):
/// valid while the Recording is, cleared with it.
struct SetRootConstants { bool compute; u32 index; u32 offset; std::span<const u32> values; };
struct SetRootView { bool compute; u32 index; u32 type; u64 va; };
struct SetTopology { u32 topology; };
/// `views` lives in the Recording's vertex_buffers arena (RecordingArena).
struct SetVertexBuffers { u32 start; std::span<const VertexBufferView> views; };
struct SetIndexBuffer { u64 va; u32 size; u32 format; };
/// SOSetTargets from StartSlot. A view with `bound` false unbinds that slot.
/// `data_va` / `filled_va` are guest GPU virtual addresses; the filled-size
/// value is a 32-bit byte count at `filled_va` (Learn, BufferFilledSize).
struct SetStreamOutput {
    u32 start{0};
    struct View {
        bool bound{false};
        u64 data_va{0};
        u64 size{0};
        u64 filled_va{0};
    };
    std::vector<View> views;
};
struct SetViewports { std::vector<Viewport> viewports; };
struct SetScissors { std::vector<Rect> rects; };
struct SetRenderTargets { u32 count; std::array<Descriptor, 8> rtvs; bool has_dsv; Descriptor dsv; };
/// The command: nine descriptors inline would make every Command 1600 bytes,
/// so they live in Recording::render_targets.
struct BindRenderTargets { const SetRenderTargets* targets; };
struct SetBlendFactor { std::array<float, 4> factor; };
struct SetStencilRef { u32 front; u32 back; };
/// SetViewInstanceMask: bit i enables view instance i.
struct SetViewInstanceMask { u32 mask; };
struct SetDepthBounds { float min; float max; };
struct Draw { u32 vertex_count, instance_count, start_vertex, start_instance; };
struct DrawIndexed { u32 index_count, instance_count, start_index; i32 base_vertex; u32 start_instance; };
struct Dispatch { u32 x, y, z; u32 binding_plan{~0u}; };
/// ID3D12GraphicsCommandList6::DispatchMesh.
struct DispatchMesh { u32 x, y, z; };
struct CopyBufferRegion { GuestAddr dst; u64 dst_serial; u64 dst_offset; GuestAddr src; u64 src_serial; u64 src_offset; u64 bytes; };
struct CopyTextureRegion { CopyLocation dst; u32 x, y, z; CopyLocation src; bool has_box; u32 box[6]; };
struct CopyResource { GuestAddr dst; u64 dst_serial; GuestAddr src; u64 src_serial; };
/// One tile of CopyTiles. A buffer tile is @p bytes at @p tiled_offset.
/// A texture tile is the texel box, with @p row_pitch the full tile row
/// (Learn, CopyTiles: linear within each 64 KiB tile). @p buffer_offset is
/// into the linear buffer, resource-relative.
struct CopyTile {
    u32 index{0};
    u64 buffer_offset{0};
    u64 tiled_offset{0};
    u64 bytes{0};
    u32 level{0};
    u32 slice{0};
    u32 x{0};
    u32 y{0};
    u32 width{0};
    u32 height{0};
    u64 row_pitch{0};
    bool texture{false};
};
struct CopyTiles {
    GuestAddr tiled{0};
    u64 tiled_serial{0};
    GuestAddr buffer{0};
    u64 buffer_serial{0};
    bool to_tiled{false};
    std::vector<CopyTile> tiles;
};
struct ResolveSubresource { GuestAddr dst; u64 dst_serial; u32 dst_sub; GuestAddr src; u64 src_serial; u32 src_sub; u32 format; u32 dst_x{0}; u32 dst_y{0}; bool has_rect{false}; std::array<i32, 4> rect{}; u32 mode{0x3u}; };
struct ClearRenderTarget { Descriptor rtv; std::array<float, 4> color; std::vector<Rect> rects; };
struct ClearDepthStencil { Descriptor dsv; u32 flags; float depth; u8 stencil; std::vector<Rect> rects; };
struct ClearUnorderedAccess { Descriptor uav; bool is_float; std::array<u32, 4> values; std::vector<Rect> rects; };
/// DiscardResource of whole subresources [first, first + count) of a
/// texture (a discard of rectangles, or of a buffer, records nothing).
struct DiscardResource { GuestAddr resource; u64 serial; u32 first; u32 count; };
struct Event { u32 kind; std::string label; };  ///< 0 marker, 1 begin, 2 end
struct ExecuteBundle { std::shared_ptr<const Recording> bundle; };
struct WriteImmediate { std::vector<std::pair<u64, u32>> writes; };
/// `attachments`: a transition out of RENDER_TARGET or DEPTH_WRITE
/// (GraphicsBackendDevice::attachment_barrier at replay).
struct Barrier {
    bool uav;
    bool attachments;
    /// Every barrier in the call is a transition to a fragment-side or copy
    /// state (ordering_barrier_fragment): no vertex-stage consumer.
    /// Empty means unconditional (aliases, enhanced barriers, or unknown
    /// storage). Weak native-resource ownership avoids keeping dead guest
    /// allocations alive until a command list is reset. Replay falls back
    /// to an unconditional boundary if any referenced texture has expired.
    /// Lives in the Recording's barrier_textures arena (RecordingArena).
    std::span<const std::weak_ptr<::vitreo::graphics::BackendTexture2D>> attachment_textures{};
    bool fragment_consumers{false};
    /// The endpoints of aliasing barriers (attachment_barrier: they order
    /// every resource sharing the memory). attachment_textures holds only
    /// transitions (attachment_transition). Both empty: unconditional.
    /// Lives in the Recording's barrier_textures arena, as attachment_textures.
    std::span<const std::weak_ptr<::vitreo::graphics::BackendTexture2D>> alias_textures{};
    /// From ID3D12GraphicsCommandList7::Barrier: without the backend's
    /// precise_attachment_transitions(), the unconditional boundary.
    bool enhanced{false};
    /// What the call orders (GraphicsBackendDevice::stage_barrier): every
    /// stage the states name, and what remains of it in a list with neither
    /// Recording::graphics_writes nor vertex_textures.
    StageOrder order{};
    StageOrder common{};
};
struct ClearState { GuestAddr pso; u64 serial; };
struct Query { GuestAddr heap; u64 serial; u32 type; u32 index; bool begin; };
struct ResolveQuery { GuestAddr heap; u64 heap_serial; u32 type; u32 start; u32 count; GuestAddr dst; u64 dst_serial; u64 offset; };
struct SetPredication { GuestAddr buffer; u64 serial; u64 offset; u32 op; };
struct ExecuteIndirect { GuestAddr signature; u64 signature_serial; u32 max_count; GuestAddr args; u64 args_serial; u64 args_offset; GuestAddr count; u64 count_serial; u64 count_offset; };
/// One surface of a suspending or resuming render pass. Identity is the
/// view (resource, subresource, format, flags) plus the access types.
/// Clear values are compared only for a CLEAR beginning: Learn requires
/// the suspending and resuming passes to name identical views and access.
struct RenderPassSurface {
    GuestAddr resource{0};
    u64 serial{0};
    u32 mip{0};
    u32 slice{0};
    u32 array_size{0};
    u32 format{0};
    u32 flags{0};
    u32 beginning{0};
    u32 ending{0};
    u32 stencil_beginning{0};
    u32 stencil_ending{0};
    std::array<float, 4> clear{};
    u8 stencil_clear{0};
    bool depth_stencil{false};
};

[[nodiscard]] inline bool same_render_pass_surface(const RenderPassSurface& a,
                                                   const RenderPassSurface& b) {
    if (a.resource != b.resource || a.serial != b.serial || a.mip != b.mip ||
        a.slice != b.slice || a.array_size != b.array_size ||
        a.format != b.format || a.flags != b.flags ||
        a.beginning != b.beginning || a.ending != b.ending ||
        a.depth_stencil != b.depth_stencil ||
        a.stencil_beginning != b.stencil_beginning ||
        a.stencil_ending != b.stencil_ending) {
        return false;
    }
    if (!a.depth_stencil &&
        a.beginning == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR &&
        a.clear != b.clear) {
        return false;
    }
    if (a.depth_stencil &&
        a.beginning == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR &&
        a.clear[0] != b.clear[0]) {
        return false;
    }
    if (a.depth_stencil &&
        a.stencil_beginning == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR &&
        a.stencil_clear != b.stencil_clear) {
        return false;
    }
    return true;
}

[[nodiscard]] inline bool same_render_pass(
    const std::vector<RenderPassSurface>& a, bool a_uav,
    const std::vector<RenderPassSurface>& b, bool b_uav) {
    if (a_uav != b_uav || a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
        if (!same_render_pass_surface(a[i], b[i])) return false;
    }
    return true;
}

/// End of a SUSPENDING_PASS. Replay copies each surface aside so a later
/// RESUMING_PASS in the same ExecuteCommandLists can put that local copy
/// back. A UAV write to one of these surfaces in between is overwritten by
/// that restore (Learn / DirectX-Specs: no GPU work belongs between the
/// pair; the local render-target copy is what the resume continues from).
struct RenderPassSuspend {
    std::vector<RenderPassSurface> surfaces;
    bool allow_uav{false};
};

/// BuildRaytracingAccelerationStructure: the VAs, the inputs as read at
/// the call, and the postbuild descs to emit after it ({DestBuffer,
/// InfoType}).
struct BuildAccelerationStructure {
    u64 dest{0};
    u64 source{0};
    u64 scratch{0};
    RtInputs inputs;
    std::vector<std::pair<u64, u32>> postbuild;
};
struct CopyAccelerationStructure { u64 dest; u64 source; u32 mode; };
struct EmitAccelerationStructurePostbuild { u64 dest; u32 type; std::vector<u64> sources; };
struct SetPipelineState1 { GuestAddr object; u64 serial; };
struct DispatchRays {
    u64 raygen{0}, raygen_size{0};
    u64 miss{0}, miss_size{0}, miss_stride{0};
    u64 hit{0}, hit_size{0}, hit_stride{0};
    u64 callable{0}, callable_size{0}, callable_stride{0};
    u32 width{0}, height{0}, depth{0};
};

/// Start of a RESUMING_PASS, recorded ahead of the beginning clears.
/// @p clear_count is how many following clear commands replay skips when
/// the suspended pass matches: the clear already happened on the first
/// segment, and the local copy is the contents the resume draws on.
struct RenderPassResume {
    std::vector<RenderPassSurface> surfaces;
    bool allow_uav{false};
    u32 clear_count{0};
};
}  // namespace cmd

using Command = std::variant<
    cmd::SetPipelineState, cmd::SetRootSignature, cmd::SetDescriptorHeaps,
    cmd::SetRootTable, cmd::SetRootConstants, cmd::SetRootView,
    cmd::SetTopology, cmd::SetVertexBuffers, cmd::SetIndexBuffer,
    cmd::SetStreamOutput,
    cmd::SetViewports, cmd::SetScissors, cmd::BindRenderTargets,
    cmd::SetBlendFactor, cmd::SetStencilRef, cmd::SetViewInstanceMask,
    cmd::SetDepthBounds, cmd::Draw,
    cmd::DrawIndexed, cmd::Dispatch, cmd::CopyBufferRegion,
    cmd::CopyTextureRegion, cmd::CopyResource, cmd::CopyTiles,
    cmd::ResolveSubresource,
    cmd::ClearRenderTarget, cmd::ClearDepthStencil,
    cmd::ClearUnorderedAccess, cmd::DiscardResource, cmd::Event, cmd::ExecuteBundle,
    cmd::WriteImmediate, cmd::Barrier, cmd::ClearState, cmd::Query,
    cmd::ResolveQuery, cmd::SetPredication, cmd::ExecuteIndirect,
    cmd::RenderPassSuspend, cmd::RenderPassResume,
    cmd::DispatchMesh,
    cmd::BuildAccelerationStructure, cmd::CopyAccelerationStructure,
    cmd::EmitAccelerationStructurePostbuild, cmd::SetPipelineState1, cmd::DispatchRays>;

static_assert(sizeof(Command) <= 256, "a large command belongs in a RecordingArena");

/// A Recording's commands, in fixed chunks taken from a free list every
/// recording shares. An app keeps hundreds of allocators and any of them may
/// once record a long list: with a contiguous buffer each kept the capacity
/// of its longest one (one game: 1700 buffers, 8 GB). Here
/// clear() gives the chunks back, so what is held is what is recorded. A
/// command's address is stable until clear(): the replay keys prepared draws
/// by it.
class CommandStore {
public:
    static constexpr usize kChunkCommands = 64;
    struct Chunk {
        alignas(Command) std::byte storage[sizeof(Command) * kChunkCommands];
    };
    /// Idle chunks the shared free list keeps; more are freed.
    static constexpr usize kIdleBytes = usize{32} << 20u;

    class const_iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = Command;
        using difference_type = std::ptrdiff_t;
        using pointer = const Command*;
        using reference = const Command&;
        const_iterator() = default;
        const_iterator(const CommandStore* store, usize index) : m_store(store), m_index(index) {}
        reference operator*() const { return (*m_store)[m_index]; }
        pointer operator->() const { return &(*m_store)[m_index]; }
        const_iterator& operator++() { ++m_index; return *this; }
        const_iterator operator++(int) { auto was = *this; ++m_index; return was; }
        bool operator==(const const_iterator& other) const { return m_index == other.m_index; }

    private:
        const CommandStore* m_store{nullptr};
        usize m_index{0};
    };

    CommandStore() = default;
    CommandStore(const CommandStore&) = delete;
    CommandStore& operator=(const CommandStore&) = delete;
    ~CommandStore() { clear(); }

    template <typename... Args>
    Command& emplace_back(Args&&... args) {
        if (m_size == m_chunks.size() * kChunkCommands) m_chunks.push_back(take_chunk());
        Command* at = ::new (static_cast<void*>(address(m_size)))
            Command(std::forward<Args>(args)...);
        ++m_size;
        return *at;
    }
    [[nodiscard]] Command& operator[](usize index) { return *std::launder(address(index)); }
    [[nodiscard]] const Command& operator[](usize index) const {
        return *std::launder(address(index));
    }
    [[nodiscard]] usize size() const noexcept { return m_size; }
    [[nodiscard]] bool empty() const noexcept { return m_size == 0; }
    [[nodiscard]] usize capacity_bytes() const noexcept { return m_chunks.size() * sizeof(Chunk); }
    [[nodiscard]] const_iterator begin() const { return {this, 0}; }
    [[nodiscard]] const_iterator end() const { return {this, m_size}; }
    /// Destroys the commands and gives every chunk back.
    void clear() noexcept;
    /// Bytes of idle chunks in the shared free list.
    [[nodiscard]] static usize idle_bytes();

private:
    [[nodiscard]] Command* address(usize index) const {
        return reinterpret_cast<Command*>(m_chunks[index / kChunkCommands]->storage) +
               index % kChunkCommands;
    }
    [[nodiscard]] static std::unique_ptr<Chunk> take_chunk();
    std::vector<std::unique_ptr<Chunk>> m_chunks;
    usize m_size{0};
};

/// Maps shader slots to root parameters and table-relative offsets. No
/// descriptor records, heaps, GPU VAs or native backings are captured.
struct ClosedComputeBindingPlan {
    struct TableRange {
        u64 offset;
        u32 set;
        u32 slot;
        u32 count;
    };
    struct Parameter {
        u32 index;
        u32 set;
        u32 slot;
        std::vector<TableRange> ranges;
    };
    u64 pso_serial;
    std::shared_ptr<const RootLayout> root;
    std::vector<Parameter> parameters;
    std::vector<usize> heap_window_segments;
    u32 heap_window_param_words{4};
};

[[nodiscard]] std::optional<ClosedComputeBindingPlan> make_closed_compute_binding_plan(
    const PipelineState& pso, const RootSignature& root);

/// Append-only side storage of one Recording for the variable-length parts
/// of its commands (root constants, vertex-buffer views, barrier textures):
/// a command keeps a span into it instead of owning a vector, so recording
/// such a call does not allocate once the arena has grown, and a pooled
/// Recording keeps the chunks across clear() (the recording pool's Reset).
/// Elements never move: a span stays valid until clear() or the arena's
/// destruction -- the Recording's own lifetime, since commands are never
/// copied out of the Recording that recorded them.
template <typename T>
class RecordingArena {
public:
    /// Room for @p n contiguous elements, stable until clear(). A reused
    /// trivial element keeps its old value: the caller writes all @p n.
    [[nodiscard]] T* allocate(usize n) {
        if (n == 0) return nullptr;
        while (m_current < m_chunks.size()) {
            Chunk& chunk = m_chunks[m_current];
            if (chunk.capacity - chunk.used >= n) {
                T* at = chunk.data.get() + chunk.used;
                chunk.used += n;
                return at;
            }
            if (chunk.used == 0) break;  // too small even when empty
            ++m_current;
        }
        // A fresh chunk, put where the walk stopped: earlier chunks keep
        // their contents, an empty one too small is pushed after it.
        const usize capacity = std::max(n, kChunkElements);
        Chunk fresh{std::make_unique<T[]>(capacity), capacity, n};
        T* at = fresh.data.get();
        m_chunks.insert(m_chunks.begin() + static_cast<std::ptrdiff_t>(
                            std::min(m_current, m_chunks.size())),
                        std::move(fresh));
        return at;
    }
    /// Copies @p n elements from @p first into the arena.
    template <typename It>
    [[nodiscard]] std::span<const T> append(It first, usize n) {
        T* at = allocate(n);
        for (usize i = 0; i < n; ++i, ++first) at[i] = *first;
        return {at, n};
    }
    /// Drops the contents (non-trivial elements are reset, releasing what
    /// they hold) and keeps the chunks, trimming them to four times what
    /// this use needed (at least one chunk).
    void clear() noexcept {
        usize used_chunks = 0;
        for (Chunk& chunk : m_chunks) {
            if (chunk.used == 0) continue;
            ++used_chunks;
            if constexpr (!std::is_trivially_destructible_v<T>) {
                for (usize i = 0; i < chunk.used; ++i) chunk.data[i] = T{};
            }
            chunk.used = 0;
        }
        const usize keep = std::max<usize>(used_chunks * 4, 1);
        if (m_chunks.size() > keep) m_chunks.resize(keep);
        m_current = 0;
    }
    /// Bytes reserved (profile accounting).
    [[nodiscard]] usize capacity_bytes() const noexcept {
        usize total = 0;
        for (const Chunk& chunk : m_chunks) total += chunk.capacity * sizeof(T);
        return total;
    }

private:
    static constexpr usize kChunkElements = std::max<usize>(4096 / sizeof(T), 16);
    struct Chunk {
        std::unique_ptr<T[]> data;
        usize capacity{0};
        usize used{0};
    };
    std::vector<Chunk> m_chunks;
    usize m_current{0};
};

/// A closed command list's commands. Immutable once closed and shared with
/// every execution that captured it, so a list reset and re-recorded while an
/// earlier submission is still waiting on a fence replays what was submitted.
struct Recording {
    Recording() { ::vitreo::graphics::frame_profile::adjust_live("recordings", 1); }
    ~Recording() {
        if (pooled) return;  // retire_to_pool already uncounted it
        ::vitreo::graphics::frame_profile::adjust_live("recordings", -1);
        ::vitreo::graphics::frame_profile::adjust_live("recording-KB",
                                                      -static_cast<i64>(counted_kb));
    }
    Recording(const Recording&) = delete;
    Recording& operator=(const Recording&) = delete;
    /// Command storage counted into the profile's live{recording-KB} at Close.
    u64 counted_kb{0};
    u32 type{0};
    bool has_dispatch{false};
    /// A pipeline the list binds reaches a UAV or stream output from a
    /// graphics stage, or reads a texture before the pixel shader. Few do,
    /// so the barriers of other lists leave those stages out
    /// (cmd::Barrier::common) and such a list is ordered as a whole
    /// (Replayer::run_list).
    bool graphics_writes{false};
    bool vertex_textures{false};
    CommandStore commands;
    /// The commands' variable-length parts (RecordingArena).
    RecordingArena<u32> root_constants;
    RecordingArena<VertexBufferView> vertex_buffers;
    RecordingArena<cmd::SetRenderTargets> render_targets;
    RecordingArena<std::weak_ptr<::vitreo::graphics::BackendTexture2D>> barrier_textures;
    std::vector<ClosedComputeBindingPlan> compute_binding_plans;
    /// The pipeline state passed to CreateCommandList / Reset.
    GuestAddr initial_pso{0};
    u64 initial_pso_serial{0};
    /// Backend compiles still pending when the list bound their pipelines
    /// (Frontend::note_pipeline_use): ExecuteCommandLists waits for them
    /// without the frontend lock before it replays.
    std::vector<std::shared_ptr<DeferredPipelineBuild>> pending_builds;
    /// The list's translation into backend operations, queued at Close
    /// (VITREO_D3D12_CLOSE_TRANSLATE); null: it replays at execute.
    std::shared_ptr<CloseJob> translated;
    /// Held in a RecordingPool's free list (not counted live); `dirty`: its
    /// contents are still those of its last use.
    bool pooled{false};
    bool dirty{false};
};

/// The recording storage of one command allocator (Learn,
/// ID3D12CommandAllocator::Reset: "re-use the memory that is associated with
/// the command allocator"). A Recording taken from here returns to it when
/// its last reference goes, wherever that is (often the replay thread):
/// the return gives back the command chunks (CommandStore) and pushes the
/// pointer. Its other contents are dropped, keeping the
/// arenas' capacity, at the allocator's next Reset (the point where the app
/// says the GPU is done with them) or when it is taken again, on the
/// recording thread. Reuse waits for the last reference, so an app that
/// resets an allocator early cannot corrupt a submission still in flight.
/// VITREO_D3D12_RECORDING_POOL (default on; 0 = every list Reset allocates
/// a new Recording and the last reference frees it).
struct RecordingPool {
    RecordingPool() = default;
    RecordingPool(const RecordingPool&) = delete;
    RecordingPool& operator=(const RecordingPool&) = delete;
    ~RecordingPool();
    std::mutex mutex;
    std::vector<Recording*> free;  // owned
    bool closed{false};            // the allocator is gone: free on return
    /// Recordings handed out since the last allocator Reset, and its decaying
    /// maximum over Resets: the pool keeps at most kTrimFactor x high_water.
    u32 taken_since_reset{0};
    u32 high_water{0};
    static constexpr u32 kTrimFactor = 2;
    /// Bound for an allocator that is never Reset.
    static constexpr usize kHardCap = 256;
};

/// A Recording from @p pool (a fresh one when the pool is null or empty).
[[nodiscard]] std::shared_ptr<Recording> take_recording(
    const std::shared_ptr<RecordingPool>& pool);
/// At ID3D12CommandAllocator::Reset: clear the pooled recordings and trim
/// the pool to kTrimFactor x its recent high-water mark.
void reset_recording_pool(RecordingPool& pool);
/// The allocator is released: free the pool's recordings, and free those
/// still referenced when their last reference goes.
void close_recording_pool(RecordingPool& pool);

struct CommandAllocator final : Object {
    CommandAllocator() : Object(Kind::CommandAllocator) {}
    u32 type{0};
    /// Lists currently recording against this allocator (Learn: Reset fails
    /// while one is; an allocator backs one recording list at a time).
    /// Atomic: list Reset/Close run under the shared frontend lock.
    std::atomic<u32> recording_lists{0};
    /// Recordings of lists reset against this allocator (null: pool off).
    std::shared_ptr<RecordingPool> recordings;
    ~CommandAllocator() override {
        if (recordings) close_recording_pool(*recordings);
    }
};

struct CommandList final : Object {
    CommandList() : Object(Kind::CommandList) {}
    /// Raises fast_entry_generation(): a per-thread fast-entry cache
    /// (Frontend::command_list_entry) naming this list is stale from now.
    ~CommandList() override;
    GuestAddr allocator{0};
    u32 type{0};
    u32 node_mask{0};
    bool closed{false};
    /// The first error hit while recording (Learn, Close: "E_FAIL if ... an
    /// invalid API was called during command list recording"), reported by
    /// Close and, since such a list can never be reset, by Reset.
    u32 record_error{0};
    std::shared_ptr<Recording> recording;
    /// BeginRenderPass .. EndRenderPass (Tier 0: the pass is recorded as
    /// the clears, bindings and resolves it stands for). A suspending pass
    /// keeps its surfaces so a resuming pass on this list can be checked
    /// against them while recording; the local copy itself is taken when
    /// the list executes.
    bool in_render_pass{false};
    bool render_pass_suspending{false};
    bool render_pass_allow_uav{false};
    std::vector<cmd::RenderPassSurface> render_pass_surfaces;
    bool render_pass_suspend_open{false};
    bool render_pass_suspend_uav{false};
    std::vector<cmd::RenderPassSurface> render_pass_suspend_surfaces;
    std::vector<cmd::ResolveSubresource> render_pass_resolves;
    /// Query indices begun and not yet ended, by heap and index.
    std::vector<std::pair<GuestAddr, u32>> open_queries;
    /// The descriptor heaps SetDescriptorHeaps last bound while recording
    /// (CBV_SRV_UAV, SAMPLER), and whether it was called: a bundle that sets
    /// heaps must be executed where the same heaps are set (Learn, "Creating
    /// and recording command lists and bundles"; measured, a06 bundles).
    std::array<GuestAddr, 2> heaps{};
    bool heaps_set{false};
};

/// The value of a fence: one per CreateFence, shared by every ID3D12Fence
/// OpenSharedHandle makes of it (measured, a04s fence: a signal or a
/// lowering through either object is seen through the other) and kept alive
/// by its NT handles.
struct FenceTimeline {
    FenceTimeline() = default;
    FenceTimeline(const FenceTimeline&) = delete;
    FenceTimeline& operator=(const FenceTimeline&) = delete;
    /// Stops the GPU event bridge watching the timeline (d3d12_queue.cpp).
    ~FenceTimeline();
    /// Shared so a blocking wait that drops the frontend lock keeps the
    /// timeline alive if the fence is released meanwhile.
    std::shared_ptr<::vitreo::graphics::BackendFence> backend;
    /// The highest value a signal has been SUBMITTED for, from a queue or the
    /// CPU. A queue wait on a value at or below it can be recorded as a GPU
    /// wait: the signal was submitted to the backend before it.
    /// Written under Frontend::m_remove_mutex (a CPU Signal that raises the
    /// fence may run beside replay, Frontend::cpu_signal_raise); atomic so
    /// the replay thread's unlocked reads in pump_queue are well defined.
    std::atomic<u64> submitted{0};
    /// Queue Waits on this timeline held in a CommandQueue::pending list.
    /// Raised under Frontend::m_remove_mutex before the Wait is pushed and
    /// checked (pump_queue), lowered when it leaves the list. While it is 0
    /// no queue's held work can be released by a CPU Signal of this fence,
    /// so a raising CPU Signal needs no replay ownership.
    std::atomic<u32> queued_waits{0};
    /// The newest value a queue Signal set `backend` to, or has the CPU set it
    /// to once it has written deferred query values (Frontend::queue_signal):
    /// the work before that Signal is in the backend queue. 0: none since the
    /// timeline began. Replay lock.
    u64 in_stream{0};
    /// The queue that signalled in_stream is independent (CommandQueue): its
    /// work is ahead only of other independent queues'.
    bool in_stream_independent{false};
    /// The CPU raises the timeline to in_stream after the deferred query
    /// values up to this one (Frontend::m_resolves_handed), for which the GPU
    /// does not wait. 0: after none. Replay lock.
    u64 in_stream_resolves{0};
    /// Timelines replaced by a lowering Signal, kept while GPU work recorded
    /// against them may still run.
    std::vector<std::shared_ptr<::vitreo::graphics::BackendFence>> retired;
    /// Threads blocked with a NULL event (Frontend::wait_timelines), woken
    /// when a lowering replaces `backend` or the device is removed: the
    /// backend's notification only covers the timeline it was armed on.
    /// Frontend::m_remove_mutex, as are `backend` and `removed`.
    std::vector<FenceWakeWord*> waiters;
    /// The device was removed: the fence reads UINT64_MAX from now on and
    /// every wait on it is satisfied (Learn, GetCompletedValue).
    bool removed{false};
};

struct Fence final : Object {
    Fence() : Object(Kind::Fence) {}
    u32 flags{0};
    std::shared_ptr<FenceTimeline> timeline{std::make_shared<FenceTimeline>()};
};

/// The frames a swap chain has accepted whose GPU work is not finished: the
/// DXGI present queue. Learn (IDXGIDevice1::SetMaximumFrameLatency): three
/// by default, and Present blocks while it is full.
class PresentBacklog {
public:
    static constexpr u32 MAX_FRAMES = 3;

    /// One accepted frame. It leaves the queue when its GPU work completes,
    /// or when whatever carried it is dropped.
    class Frame {
    public:
        explicit Frame(std::shared_ptr<PresentBacklog> queue) : m_queue(std::move(queue)) {
            std::lock_guard<std::mutex> lock(m_queue->m_mutex);
            ++m_queue->m_frames;
        }
        ~Frame() {
            {
                std::lock_guard<std::mutex> lock(m_queue->m_mutex);
                --m_queue->m_frames;
            }
            m_queue->m_retired.notify_all();
        }
        Frame(const Frame&) = delete;
        Frame& operator=(const Frame&) = delete;

    private:
        std::shared_ptr<PresentBacklog> m_queue;
    };

    [[nodiscard]] bool full() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_frames >= MAX_FRAMES;
    }
    /// Waits for a place. False after @p limit: the queue is held behind a
    /// fence wait only the caller may be able to end.
    [[nodiscard]] bool wait_for_place(std::chrono::milliseconds limit) {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_retired.wait_for(lock, limit, [&] { return m_frames < MAX_FRAMES; });
    }

private:
    mutable std::mutex m_mutex;
    diagnostics::wait_trace::Condition<std::condition_variable> m_retired{
        diagnostics::wait_trace::Kind::D3d12Queue};
    u32 m_frames{0};
};

struct CommandQueue final : Object {
    CommandQueue() : Object(Kind::CommandQueue) {}
    u32 type{0};
    i32 priority{0};
    u32 flags{0};
    u32 node_mask{0};
    /// Work submitted while this queue waits on a fence value no signal has
    /// been submitted for yet. Recording such a wait into the single backend
    /// queue would deadlock it (the signal would be queued behind the wait),
    /// so the queue holds its later work here until the signal is submitted.
    struct Pending {
        enum class Op : u8 { Execute, Signal, Wait, Present, TileMappings };
        Op op{Op::Execute};
        std::vector<std::shared_ptr<const Recording>> recordings;
        /// TileMappings: run after the ops queued ahead of it, so a mapping
        /// submitted while this queue waits on a fence stays behind that
        /// wait in the one backend stream.
        std::function<void()> tile_mappings;
        GuestAddr fence{0};
        u64 fence_serial{0};
        u64 value{0};
        /// Present: the chain, the buffer shown (resource address +
        /// serial), SyncInterval and flags.
        GuestAddr chain{0};
        u64 chain_serial{0};
        GuestAddr buffer{0};
        u64 buffer_serial{0};
        u32 sync_interval{0};
        u32 present_flags{0};
        // An accepted host-asynchronous frame owns its native source and
        // presenter until its ordered show or the queue cancels it.
        std::shared_ptr<::vitreo::graphics::BackendSwapChain> present_backend;
        std::shared_ptr<::vitreo::graphics::BackendTexture2D> present_texture;
        /// The host-asynchronous frame's place in its chain's present queue.
        std::shared_ptr<PresentBacklog::Frame> present_frame;
    };
    std::deque<Pending> pending;
    /// Its work does not wait for that of normal queues but where a fence says
    /// so (Learn, D3D12_COMMAND_QUEUE_PRIORITY). Normal ones share a stream,
    /// which runs their work in the order it was submitted; a program gives
    /// HIGH to the queue whose work must not wait for that, such as the one
    /// it composes and presents frames on.
    [[nodiscard]] bool independent() const {
        return priority == static_cast<i32>(D3D12_COMMAND_QUEUE_PRIORITY_HIGH);
    }
};

/// IDXGISwapChain4 on an ID3D12CommandQueue (d3d12_swapchain.cpp): flip
/// model only, its buffers ID3D12Resource objects, Present ordered on the
/// queue.
struct SwapChain final : Object {
    SwapChain() : Object(Kind::SwapChain) {}
    GuestAddr queue{0};
    GuestAddr factory{0};
    GuestAddr restrict_output{0};
    u64 hwnd{0};
    bool composition{false};
    /// HWND of the DirectComposition target whose committed visual has this
    /// chain as content. Zero until that Commit. Not OutputWindow: GetHwnd
    /// stays invalid and GetDesc keeps a null window (Learn,
    /// CreateSwapChainForComposition).
    GuestAddr composition_hwnd{0};
    std::shared_ptr<::vitreo::graphics::BackendCompositionLayerDesc> composition_layer;
    /// The buffer Present made available before a visual was bound. Commit
    /// shows this one; a later Present replaces it. D3D12 names buffers by
    /// index, so the retained frame is this resource, not "buffer 0".
    struct DeferredPresent {
        GuestAddr buffer{0};
        u64 serial{0};
        u32 sync_interval{0};
        u32 flags{0};
    };
    std::optional<DeferredPresent> deferred_present;
    /// show sets this when a bound composition present cannot be shown.
    /// present turns it into DXGI_ERROR_INVALID_CALL and does not advance.
    bool composition_present_failed{false};
    /// DXGI_SWAP_CHAIN_DESC1.
    u32 width{0}, height{0}, format{0}, stereo{0}, buffer_usage{0};
    u32 buffer_count{0}, scaling{0}, swap_effect{0}, alpha_mode{0}, flags{0};
    /// DXGI_SWAP_CHAIN_FULLSCREEN_DESC.
    u32 refresh_numerator{0}, refresh_denominator{0}, scanline_ordering{0};
    u32 fullscreen_scaling{0};
    /// Exclusive full-screen, the state machine shared with the D3D11
    /// chains (winapi/graphics/dxgi/dxgi_exclusive_fullscreen.hpp).
    dxgi::ExclusiveState exclusive;
    /// The buffers (ID3D12Resource), each holding the chain's reference.
    std::vector<GuestAddr> buffers;
    u32 current{0};
    u32 present_count{0};
    u64 last_present_qpc{0};
    /// Shared frontend callers serialize ring admission and index queries
    /// here. An exclusive frontend owner already excludes both.
    std::mutex present_mutex;
    /// The frames accepted ahead of the GPU, which bound a blocking chain's
    /// host-queued Presents (IDXGIDevice1::SetMaximumFrameLatency).
    std::shared_ptr<PresentBacklog> backlog{std::make_shared<PresentBacklog>()};
    /// Host-queued Presents (try_async_present) whose submission-worker
    /// step has not run yet. A FRAME_LATENCY_WAITABLE_OBJECT chain queues
    /// any number of them in order (the application paces on the object);
    /// kHostPresentQueueCap bounds them anyway.
    std::atomic<u32> host_presents_unrun{0};
    std::shared_ptr<::vitreo::graphics::BackendSwapChain> backend;
    /// One GPU point per present whose frame the GPU has not finished: the
    /// DXGI present queue DO_NOT_WAIT tests.
    using FramePoint = std::variant<std::shared_ptr<::vitreo::graphics::GpuTimestamp>,
                                    std::shared_ptr<::vitreo::graphics::GpuCompletion>>;
    std::deque<FramePoint> frames_in_flight;
    std::array<float, 4> background{0.0f, 0.0f, 0.0f, 1.0f};
    u32 rotation{1};  // DXGI_MODE_ROTATION_IDENTITY
    u32 source_width{0}, source_height{0};
    u32 max_frame_latency{1};
    /// FRAME_LATENCY_WAITABLE_OBJECT: the semaphore, shared with the GPU
    /// completion callbacks that release it (they may outlive the chain).
    struct Latency {
        std::mutex mutex;
        u64 handle{0};
        u32 cap{1};
        bool alive{true};
    };
    std::shared_ptr<Latency> latency;
    u32 color_space{0};
    std::array<float, 6> matrix{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    u32 hdr_metadata_type{0};
    std::vector<u8> hdr_metadata;
};

// =============================================================================
// The frontend
// =============================================================================

/// One CreateStateObject / AddToStateObject call's working state
/// (d3d12_state_object.cpp).
struct StateObjectBuild;

/// One recording method's shared state (d3d12_command_list.cpp).
struct CommandListRecordState;

class Frontend;

/// Guest calls this thread deferred until it leaves the frontend lock
/// (Frontend::call_guest_unlocked).
struct DeferredGuestCall {
    const Frontend* frontend{nullptr};
    std::function<void()> call;
};
inline thread_local std::vector<DeferredGuestCall> t_deferred_guest_calls;

class Frontend {
public:
    Frontend(GuestMemory& memory, bool is_64bit,
             ::vitreo::graphics::GraphicsBackendDevice& backend);
    ~Frontend();

    void set_method_thunks(const D3D12Manager::MethodThunks& thunks);
    void set_guest_function_caller(GuestFunctionCaller caller);

    // Exports (the root-signature ones are d3d12_root_signature.cpp's).
    void D3D12CreateDevice(Marshaler& m);
    void D3D12GetDebugInterface(Marshaler& m);
    void D3D12EnableExperimentalFeatures(Marshaler& m);
    void D3D12GetInterface(Marshaler& m);

    /// Every vtable slot of every interface arrives here.
    void method(Marshaler& m, usize table, usize slot);
    /// The recording slots of ID3D12GraphicsCommandList (Close onward) by a
    /// short prelude (VITREO_D3D12_CMDLIST_FAST_ENTRY): the Recording-mode
    /// hold method() takes for them, then the list through a per-thread
    /// (frontend, interface pointer) -> CommandList cache validated by
    /// fast_entry_generation(), then command_list_method. Anything the
    /// cache cannot answer (a tear-off, a dead or foreign pointer, a nested
    /// call) goes through method().
    void command_list_entry(Marshaler& m, usize slot);
    /// The same for the ID3D12Device slots a recording thread calls between
    /// its draws (the in-chain ones: descriptor writes and copies and layout
    /// queries), which method() takes under the Shared hold.
    void device_entry(Marshaler& m, usize slot);
    /// The two for a slot of d3d12_method_is_brief, when this thread holds no
    /// frontend lock, no exclusive caller is in or waiting, and the object is
    /// a live one of its kind; else false, with nothing done.
    [[nodiscard]] bool brief_command_list_entry(Marshaler& m, usize slot);
    [[nodiscard]] bool brief_device_entry(Marshaler& m, usize slot);

    [[nodiscard]] bool is_device(GuestAddr address);
    [[nodiscard]] bool is_command_queue(GuestAddr address);

    // -- object model (d3d12_objects.cpp) -----------------------------------
    [[nodiscard]] Object* find_staged_object(GuestAddr address);
    [[nodiscard]] Object* find_object(GuestAddr address) {
        const auto entry = m_objects.find(address);
        if (entry != m_objects.end()) return entry->second.get();
        return m_has_staged_objects.load(std::memory_order_acquire)
            ? find_staged_object(address) : nullptr;
    }
    /// Whether @p test holds for any live object, the staged ones included.
    template <typename Test>
    [[nodiscard]] bool any_object(const Test& test) {
        for (const auto& [address, object] : m_objects) {
            if (test(*object)) return true;
        }
        if (!m_has_staged_objects.load(std::memory_order_acquire)) return false;
        std::lock_guard<std::mutex> hold(m_staged_object_mutex);
        for (const auto& [address, object] : m_staged_objects) {
            if (test(*object)) return true;
        }
        return false;
    }
    template <typename T>
    [[nodiscard]] T* find(GuestAddr address, Kind kind) {
        Object* object = find_object(address);
        return object != nullptr && object->kind == kind ? static_cast<T*>(object) : nullptr;
    }
    /// @p address only if it still names the object recorded with @p serial.
    template <typename T>
    [[nodiscard]] T* find_serial(GuestAddr address, u64 serial, Kind kind) {
        T* object = find<T>(address, kind);
        return object != nullptr && object->serial == serial ? object : nullptr;
    }
    /// Register @p object under a fresh guest interface, or 0 when the pool is
    /// exhausted (the object is then destroyed).
    [[nodiscard]] GuestAddr publish(std::unique_ptr<Object> object);
    void merge_staged_objects();
    void add_ref(Object& object) { ++object.ref_count; }
    /// Returns the new count; destroys the object at zero.
    u32 release(GuestAddr address);
    /// The rest of a final Release once the count is zero: unregister and
    /// destroy (exclusive).
    void finish_release(std::unordered_map<GuestAddr, std::unique_ptr<Object>>::iterator entry);
    /// A final Release under the shared lock (shared_ref_count): a resource
    /// with no private interfaces, notifier, callbacks or tear-offs drops to
    /// zero and leaves the buffer-span set now; reap_deferred_releases
    /// destroys it at the next outermost exclusive call.
    [[nodiscard]] bool try_defer_final_release(Object& object);
    void reap_deferred_releases();
    /// A child's reference on its device (see create paths).
    void add_device_ref(GuestAddr device);

    [[nodiscard]] bool write_pointer(GuestAddr address, GuestAddr value);
    [[nodiscard]] bool read_pointer(GuestAddr address, GuestAddr& value) const;
    [[nodiscard]] bool read_guid(GuestAddr address, Guid& out) const;
    [[nodiscard]] u32 read_u32(GuestAddr address) const;
    [[nodiscard]] u64 read_u64(GuestAddr address) const;
    [[nodiscard]] float read_f32(GuestAddr address) const;

    /// Hand @p object to the guest through (riid, ppv) the way every Create*
    /// does: E_NOINTERFACE (object destroyed) when riid is not one it
    /// answers, else the pointer with the creation reference.
    [[nodiscard]] u32 return_new_object(std::unique_ptr<Object> object,
                                        GuestAddr iid_address,
                                        GuestAddr out_address,
                                        bool staged = false);
    [[nodiscard]] bool answers(const Object& object, const Guid& iid);

    GuestMemory& m_memory;
    const bool m_is_64bit;
    ::vitreo::graphics::GraphicsBackendDevice& m_backend;
    /// The frontend lock: every object, map and pool below; the lock map is
    /// d3d12_lock.hpp's. Taken through FrontendLock only (recursive per
    /// thread: a guest callback made under the lock may call back in).
    FrontendRwLock m_lock;
    /// Every replay and the queue state it reads and writes: held for the
    /// whole of an ExecuteCommandLists, which runs under the shared lock
    /// (exclusive holders need not take it: they exclude every replay).
    std::mutex m_replay_mutex;
    /// Device removal, CPU/queue fence timeline replacement, and the
    /// read-only GetCompletedValue snapshot (all may run under shared ownership).
    std::mutex m_remove_mutex;
    /// Every object's PrivateData (GetPrivateData / SetPrivateData /
    /// SetName run under the shared lock, lock_mode()). Recursive: held
    /// through GetPrivateData's guest AddRef, which may re-enter.
    std::recursive_mutex m_private_data_mutex;
    /// Present and tile-mapping operations queued behind a fence wait on
    /// any queue: while one is, queue Signal / Wait (which may run it) take
    /// the exclusive lock (Frontend::method).
    std::atomic<u32> m_exclusive_queue_ops{0};
    /// The submission thread (d3d12_queue.cpp, "Submission thread"):
    /// ExecuteCommandLists and queue Signal / Wait made under the shared
    /// lock run there, in the order they were called, each under the same
    /// shared + replay lock it took inline. Learn (ExecuteCommandLists):
    /// the call submits; the GPU work runs later. An exclusive call made
    /// with no lock held waits for it to empty first (Frontend::method), so
    /// it sees every earlier submission replayed, as before.
    void submit_async(std::function<void()> op, std::function<bool()> needs_exclusive = {});
    void drain_submissions();
    /// Wait for the operations queued at entry. Later operations may
    /// continue, and the caller acquires its normal frontend lock next.
    void drain_submission_prefix();
    void submission_main();
    [[nodiscard]] bool async_submit() const;
    std::mutex m_submit_mutex;
    diagnostics::wait_trace::Condition<std::condition_variable> m_submit_work{
        diagnostics::wait_trace::Kind::D3d12Queue};
    diagnostics::wait_trace::Condition<std::condition_variable> m_submit_idle{
        diagnostics::wait_trace::Kind::D3d12Queue};
    struct Submission {
        std::function<void()> run;
        /// Asked under the shared and the replay lock: the operation has to
        /// run under the exclusive lock instead (empty: it never does).
        std::function<bool()> needs_exclusive;
    };
    std::deque<Submission> m_submit_ops;
    /// What only an exclusive holder tidies: new objects move to the main
    /// map (merge_staged_objects), resources whose last Release was a shared
    /// call are destroyed. A queued Present asks for the exclusive lock when
    /// some of it has waited for this many Presents, so it is done though a
    /// frame makes no exclusive call.
    static constexpr u32 kTidyPresents = 8;
    [[nodiscard]] bool tidy_due();
    void tidy();
    /// Submission thread only.
    u32 m_presents_untidied{0};
    /// Accepted Presents still in the host FIFO. A chain's admission bit
    /// additionally covers a Present transferred to a guest fence wait.
    std::atomic<u32> m_host_presents{0};
    bool m_submit_busy{false};
    bool m_submit_stop{false};
    /// Ops queued or running: the lock-free check drain_submissions makes.
    std::atomic<bool> m_submit_pending{false};
    std::thread m_submit_thread;
    /// Times the calling thread holds the frontend lock (FrontendUnlock).
    [[nodiscard]] u32 lock_depth() const { return m_lock.depth(); }
    /// Pipeline builds running now, and the most that have run at once
    /// (build_pipeline_unlocked): what the narrowed lock buys, for tests and
    /// diagnostics.
    std::atomic<u32> m_builds_in_flight{0};
    std::atomic<u32> m_builds_in_flight_peak{0};
    GuestFunctionCaller m_guest_call;
    /// Run @p call once the calling thread holds no frontend lock -- at once
    /// when it holds none, else when FrontendLock ends its outermost hold,
    /// before the API call returns to the guest. Guest code that may block
    /// (a Release, a destruction callback) never runs under the lock: it may
    /// wait on a fence another thread's call under the lock signals.
    /// AddRef only counts (IUnknown) and runs under it.
    void call_guest_unlocked(std::function<void()> call);
    /// The calls deferred by call_guest_unlocked, in order (FrontendLock).
    void run_deferred_guest_calls();
    /// IUnknown::Release of a guest interface, through call_guest_unlocked.
    void release_guest_interface(GuestAddr pointer);
    /// DxgiManager::release_dxgi_object, through call_guest_unlocked: the
    /// DXGI lock ranks before this frontend's (run_unlocked), and the last
    /// reference releases the object's SetPrivateDataInterface interfaces.
    void release_dxgi_unlocked(GuestAddr object);

    std::array<std::vector<GuestAddr>, INTERFACE_TABLE_COUNT> m_thunks{};
    std::array<GuestAddr, INTERFACE_TABLE_COUNT> m_vtables{};
    std::vector<GuestAddr> m_object_chunks;
    GuestAddr m_next_object{0};
    GuestAddr m_object_limit{0};
    std::vector<GuestAddr> m_free_objects;
    bool m_vtables_ready{false};
    u64 m_next_serial{1};
    std::unordered_map<GuestAddr, std::unique_ptr<Object>> m_objects;
    /// New resources and heaps enter here while replay reads m_objects.
    /// Shared lookups enter this lock on a miss. Exclusive ownership
    /// moves the nodes into m_objects before operating on the registry.
    std::unordered_map<GuestAddr, std::unique_ptr<Object>> m_staged_objects;
    std::atomic<bool> m_has_staged_objects{false};
    mutable std::mutex m_staged_object_mutex;
    /// Live queue identities only. Fence propagation must not walk every
    /// resource/allocator/PSO; serials distinguish recycled guest addresses.
    std::vector<std::pair<GuestAddr, u64>> m_command_queues;
    /// Objects released so far: with m_next_serial, a generation that moves
    /// whenever m_objects gains or loses an object.
    u64 m_objects_released{0};
    /// CPU Fence::Signal calls done without (fast) and with the replay lock
    /// under the shared frontend lock; read by tests.
    std::atomic<u64> m_cpu_signals_fast{0};
    std::atomic<u64> m_cpu_signals_replayed{0};
    /// Calls of MakeResident and EnqueueMakeResident, of Evict, and the objects
    /// they named, for the memory log.
    std::atomic<u64> m_make_resident_calls{0};
    std::atomic<u64> m_make_resident_objects{0};
    std::atomic<u64> m_evict_calls{0};
    std::atomic<u64> m_evict_objects{0};
    /// Memory::buffers and the replacement of Memory::spans. Lookups take it
    /// only to build the spans of a memory whose buffers changed.
    mutable std::mutex m_buffer_spans_mutex;
    /// Spans replaced since the frontend lock was last exclusive: a replay
    /// may still read them. Freed by the next exclusive holder.
    std::vector<std::unique_ptr<const BufferSpans>> m_retired_spans;
    std::atomic<bool> m_has_retired_spans{false};
    /// A resource is being published: its writes get their marks, and its
    /// memory lists it.
    void note_resource(Resource& resource);
    /// It is released: no VA is bounded by it any more.
    void forget_resource(const Resource& resource);
    /// Replace the spans of a memory whose buffers changed. Under
    /// m_buffer_spans_mutex.
    void drop_buffer_spans(const Memory& memory);
    // -- swap chains (d3d12_swapchain.cpp) ------------------------------------
    D3D12Manager::PresentationServices m_presentation{};
    D3D12Manager::SectionServices m_sections{};
    D3D12Manager::ShaderCacheDirectories m_shader_cache_dirs{};
    enum class SwapChainApi : u8 { Legacy, Hwnd, Composition };
    void create_swap_chain(Marshaler& m, SwapChainApi api);
    void swap_chain_method(Marshaler& m, SwapChain& chain, usize slot);
    // swap_chain_method's per-slot steps (d3d12_swapchain.cpp).
    void swap_chain_query_interface(Marshaler& m, SwapChain& chain);
    void swap_chain_release(Marshaler& m, SwapChain& chain);
    void swap_chain_get_parent(Marshaler& m, SwapChain& chain);
    void swap_chain_get_device(Marshaler& m, SwapChain& chain);
    void swap_chain_present1(Marshaler& m, SwapChain& chain);
    void swap_chain_get_buffer(Marshaler& m, SwapChain& chain);
    void swap_chain_set_fullscreen_state(Marshaler& m, SwapChain& chain);
    void swap_chain_get_fullscreen_state(Marshaler& m, SwapChain& chain);
    void swap_chain_get_desc(Marshaler& m, SwapChain& chain);
    void swap_chain_get_desc1(Marshaler& m, SwapChain& chain);
    void swap_chain_get_fullscreen_desc(Marshaler& m, SwapChain& chain);
    void swap_chain_get_hwnd(Marshaler& m, SwapChain& chain);
    void swap_chain_resize_buffers(Marshaler& m, SwapChain& chain, usize slot);
    void swap_chain_resize_target(Marshaler& m, SwapChain& chain);
    void swap_chain_get_containing_output(Marshaler& m, SwapChain& chain);
    void swap_chain_get_frame_statistics(Marshaler& m, SwapChain& chain);
    void swap_chain_get_last_present_count(Marshaler& m, SwapChain& chain);
    void swap_chain_get_restrict_to_output(Marshaler& m, SwapChain& chain);
    void swap_chain_background_color(Marshaler& m, SwapChain& chain, usize slot);
    void swap_chain_set_rotation(Marshaler& m, SwapChain& chain);
    void swap_chain_get_rotation(Marshaler& m, SwapChain& chain);
    void swap_chain_set_source_size(Marshaler& m, SwapChain& chain);
    void swap_chain_get_source_size(Marshaler& m, SwapChain& chain);
    void swap_chain_set_maximum_frame_latency(Marshaler& m, SwapChain& chain, bool waitable);
    void swap_chain_get_maximum_frame_latency(Marshaler& m, SwapChain& chain, bool waitable);
    void swap_chain_get_frame_latency_waitable_object(Marshaler& m, SwapChain& chain, bool waitable);
    void swap_chain_matrix_transform(Marshaler& m, SwapChain& chain, usize slot);
    void swap_chain_check_color_space_support(Marshaler& m, SwapChain& chain);
    void swap_chain_set_color_space1(Marshaler& m, SwapChain& chain);
    void swap_chain_set_hdr_metadata(Marshaler& m, SwapChain& chain);
    /// Validation of a DXGI_SWAP_CHAIN_DESC1 for a D3D12 chain (flip model).
    [[nodiscard]] u32 validate_swap_chain(const SwapChain& chain,
                                          SwapChainApi api) const;
    /// (Re)create the chain's buffers at its current size / format / count.
    /// SetFullscreenState(TRUE, pTarget) and the Windowed=FALSE creation:
    /// may release the frontend lock for the transition, so the caller
    /// re-finds the chain afterwards.
    [[nodiscard]] u32 enter_fullscreen(GuestAddr chain, GuestAddr target);
    /// Leave exclusive full-screen; @p leave_host_space also leaves the
    /// macOS Space. May release the frontend lock like enter_fullscreen.
    void leave_fullscreen(GuestAddr chain, bool leave_host_space);
    /// ResizeTarget on a full-screen chain.
    [[nodiscard]] u32 resize_fullscreen_target(GuestAddr chain, u32 width,
                                               u32 height);
    /// Runs @p transition with the frontend and DXGI API locks released.
    void run_unlocked(const std::function<void()>& transition);
    [[nodiscard]] u32 create_swap_chain_buffers(SwapChain& chain);
    void release_swap_chain_buffers(SwapChain& chain);
    [[nodiscard]] u32 present(SwapChain& chain, u32 sync_interval, u32 flags,
                              GuestAddr dirty_rects, u32 dirty_count);
    /// False: present() answers. With @p full set, the chain's present
    /// queue holds its maximum latency: wait on it with no frontend lock,
    /// then ask again.
    [[nodiscard]] bool try_async_present(GuestAddr address, u32 sync_interval, u32 flags,
                                         std::shared_ptr<PresentBacklog>& full);
    /// IDXGISwapChain::GetBuffer answered under the shared lock when it
    /// needs no tear-off; false leaves the call to swap_chain_get_buffer.
    [[nodiscard]] bool try_shared_get_buffer(Marshaler& m);
    /// Show @p buffer of @p chain now (in queue order).
    void show(SwapChain& chain, GuestAddr buffer, u64 buffer_serial,
              u32 sync_interval, u32 flags, bool immediate_present = false,
              std::shared_ptr<PresentBacklog::Frame> frame = nullptr);
    /// IDCompositionDevice::Commit bound @p address into the visual tree of
    /// @p hwnd. False when it is not a composition chain or the presenter
    /// cannot take the layer (Commit then returns E_NOTIMPL, as D3D11).
    [[nodiscard]] bool bind_composition_swap_chain(
        GuestAddr address, GuestAddr hwnd,
        const ::vitreo::graphics::BackendCompositionLayerDesc& layer);
    [[nodiscard]] bool ensure_composition_backend(SwapChain& chain);
    [[nodiscard]] bool apply_composition_layer(SwapChain& chain);
    [[nodiscard]] bool present_swap_chain_texture(
        SwapChain& chain, ::vitreo::graphics::BackendTexture2D* texture,
        u32 sync_interval, u32 flags);
    /// ID3DBlob creation (D3D12Manager::create_blob), for GetCachedBlob.
    std::function<GuestAddr(const u8*, usize)> m_create_blob;
    /// Tear-off interface pointers (ID3DDestructionNotifier) -> owner.
    std::unordered_map<GuestAddr, GuestAddr> m_tearoffs;
    /// ID3DDestructionNotifier slots on the tear-off of @p owner.
    void notifier_method(Marshaler& m, Object& owner, usize slot);
    /// QueryInterface's answer for @p iid on @p object: the object's own
    /// pointer, its tear-off, or 0 (E_NOINTERFACE). Takes the reference.
    [[nodiscard]] GuestAddr query_interface(Object& object,
                                            const Guid& iid);
    /// The tear-off table @p object answers @p iid through, or
    /// INTERFACE_TABLE_COUNT when it is not a tear-off interface.
    [[nodiscard]] static usize tearoff_table(const Object& object,
                                             const Guid& iid);
    /// @p object's tear-off pointer for @p table, made on first use (0 when
    /// the pool is exhausted). No reference is taken.
    [[nodiscard]] GuestAddr tearoff(Object& object, usize table);
    /// A slot of a tear-off (other than ID3DDestructionNotifier) of @p owner.
    void tearoff_method(Marshaler& m, Object& owner, usize table, usize slot);

    // -- configuration and tools (d3d12_config.cpp) -------------------------
    /// D3D12CreateDevice and ID3D12DeviceFactory::CreateDevice: @p factory
    /// is null for the export (which serves the per-adapter singleton).
    [[nodiscard]] u32 create_device(GuestAddr adapter, u32 level,
                                    GuestAddr iid_address, GuestAddr out,
                                    DeviceFactory* factory);
    /// D3D12_DEVICE_FLAGS a device created under @p dred reports.
    [[nodiscard]] static u32 device_configuration_flags(const DredConfig& dred);
    /// Slots of the objects D3D12GetInterface hands out.
    void sdk_configuration_method(Marshaler& m, SdkConfiguration& config,
                                  usize slot);
    void device_factory_method(Marshaler& m, DeviceFactory& factory,
                               usize slot);
    void dred_settings_method(Marshaler& m, DredSettings& settings,
                              usize slot);
    /// D3D12GetInterface / GetConfigurationInterface for @p clsid: a new
    /// object for (riid, ppv), or the documented refusal. @p factory is the
    /// device factory asking (null: the export).
    [[nodiscard]] u32 get_configuration_interface(const Guid& clsid,
                                                  GuestAddr iid_address,
                                                  GuestAddr out,
                                                  DeviceFactory* factory);
    [[nodiscard]] DredConfig& dred_config_of(const DredSettings& settings);
    // -- pipeline libraries and shader caches (d3d12_library.cpp) ------------
    void create_pipeline_library(Marshaler& m, Device& device);
    void pipeline_library_method(Marshaler& m, PipelineLibrary& library,
                                 usize slot);
    void pipeline_library_load(Marshaler& m, PipelineLibrary& library,
                               int kind);
    [[nodiscard]] u64 library_adapter_key() const;
    [[nodiscard]] std::vector<u8> serialize_library(
        const PipelineLibrary& library) const;
    [[nodiscard]] u32 deserialize_library(const std::vector<u8>& blob,
                                          PipelineLibrary& library) const;
    /// A NUL-terminated guest UTF-16 string; false when NULL or unreadable.
    [[nodiscard]] bool read_wide_name(GuestAddr address,
                                      std::u16string& out) const;
    void create_shader_cache_session(Marshaler& m, Device& device);
    void shader_cache_session_method(Marshaler& m, ShaderCacheSession& session,
                                     usize slot);
    void release_shader_cache_session(ShaderCacheSession& session);
    /// D3D12_SHADER_CACHE_MODE_DISK: opens @p store's file (d3d12_library.cpp).
    [[nodiscard]] u32 open_disk_shader_cache(const ShaderCacheSession& session,
                                             ShaderCacheStore& store);
    /// DRIVER_VERSIONED caches' file-name tag: this device and macOS build.
    [[nodiscard]] std::string shader_cache_driver_tag() const;
    [[nodiscard]] u32 shader_cache_control(u32 kinds, u32 control);
    [[nodiscard]] u32 set_background_processing_mode(u32 mode, u32 action,
                                                     GuestAddr event,
                                                     GuestAddr further);
    std::map<Guid, std::shared_ptr<ShaderCacheStore>> m_shader_caches;

    // -- lifetime trackers (d3d12_state_object.cpp) --------------------------
    void create_lifetime_tracker(Marshaler& m, Device& device);
    void lifetime_tracker_method(Marshaler& m, LifetimeTracker& tracker,
                                 usize slot);
    // Device tear-offs.
    void dred_method(Marshaler& m, Device& device, usize slot);
    void device_tools_method(Marshaler& m, Device& device, usize slot);
    void device_configuration_method(Marshaler& m, Object& owner, usize slot);
    void compatibility_device_method(Marshaler& m, Device& device, usize slot);
    void pageable_tools_method(Marshaler& m, Object& owner, usize slot);
    /// The process's global DRED state (D3D12GetInterface's settings).
    DredConfig m_dred{};
    /// ID3D12DeviceConfiguration::SerializeVersionedRootSignature and
    /// CreateVersionedRootSignatureDeserializer: the D3D12Manager exports,
    /// reading their parameters after `this`.
    std::function<void(Marshaler&)> m_serialize_versioned_root_signature;
    std::function<void(Marshaler&)> m_create_versioned_deserializer;
    GuestAddr m_device{0};
    /// Set by the destructor: guest memory may no longer exist.
    bool m_tearing_down{false};

    [[nodiscard]] bool ensure_vtables();
    [[nodiscard]] GuestAddr allocate_interface(usize table);
    void free_interface(GuestAddr address);
    void destroy(std::unique_ptr<Object> object);

    // IUnknown / ID3D12Object / ID3D12DeviceChild, slots 0-7.
    [[nodiscard]] bool common_method(Marshaler& m, usize slot, Object& object);
    /// IUnknown AddRef / Release (slot 1 / 2) under the shared lock: true
    /// when answered, false when the call needs the exclusive path (a
    /// Release of the last reference, a tear-off, or an object whose
    /// counting is its own).
    [[nodiscard]] bool shared_ref_count(Marshaler& m, usize table, usize slot);
    /// QueryInterface (slot 0) and ID3D12DeviceChild::GetDevice (slot 7)
    /// under the shared lock, for the interfaces an object answers itself
    /// and the ones it does not have. False: a tear-off, a DXGI or
    /// configuration object, or an argument the exclusive call answers.
    [[nodiscard]] bool shared_query_interface(Marshaler& m, usize table, usize slot);
    /// Addresses whose final Release was taken shared, awaiting destruction
    /// under the exclusive lock (try_defer_final_release). Bounded: a full
    /// queue sends the next final Release down the exclusive path.
    std::mutex m_deferred_release_mutex;
    std::vector<GuestAddr> m_deferred_releases;
    std::atomic<bool> m_has_deferred_releases{false};
    static constexpr usize kMaxDeferredReleases = 4096;
    /// Diagnostic render-target dump on a marker file (d3d12_rt_dump.cpp),
    /// called at each Present.
    void maybe_rt_dump();
    /// Diagnostic: the marker /tmp/vitreo-present-dump.<pid> makes the next
    /// Present write the buffer it presents to $HOME/.vitreo/rt-dump/
    /// present-<pid>-<n>.ppm (what the window shows, without a screen
    /// capture), then removes the marker.
    void maybe_present_dump(GuestAddr buffer, u64 buffer_serial);
    /// A marker of these dumps is there, or one is being written. They read
    /// every object and set state all threads read, so such a Present runs
    /// under the exclusive lock; show() skips them under the shared one.
    [[nodiscard]] bool dump_requested() const;
    /// The stage dump (d3d12_rt_dump.cpp): with /tmp/vitreo-d3d12-stage-dump
    /// [.<pid>] present, one frame's blended draws, dispatches and
    /// ExecuteCommandLists each read back @p only (a blended draw's render
    /// target 0, which is then tracked) or every tracked target, labelled
    /// @p label; the frame's draw/dispatch states go to draws.txt. Written
    /// at the frame's Present.
    void stage_snapshot(const std::string& label, GuestAddr only = 0);
    u32 m_stage_events{0};
    /// The render targets blended draws wrote this capture (dispatches
    /// snapshot these).
    std::vector<GuestAddr> m_stage_tracked;
    struct StageShot {
        u32 execute{0};
        std::string name;
        u32 width{0}, height{0};
        ::vitreo::graphics::PixelFormat host{};
        std::shared_ptr<::vitreo::graphics::BackendReadback> readback;
    };
    /// One line per draw replayed while the stage dump captures.
    std::vector<std::string> m_stage_draws;
    /// Pipelines drawn or dispatched while capturing: their translated MSL
    /// is written beside draws.txt (<digest>.vs/.ps/.cs.metal).
    std::unordered_map<u64, std::array<std::string, 3>> m_stage_msl;
    /// Every view bound while capturing (binds.txt), and the textures they
    /// name (textures.txt: per-mip statistics at the end of the frame).
    std::vector<std::string> m_stage_binds;
    std::unordered_set<GuestAddr> m_stage_textures;
    void stage_write_textures(const std::string& dir);
    bool m_stage_capturing{false};
    u32 m_stage_executes{0};
    /// What the marker's text "WIDTH HEIGHT FIRST LAST" narrows the shots to:
    /// targets of that size, at the draws and dispatches of those draws.txt
    /// lines, and then at every draw, blended or not. An empty marker: all.
    struct StageFilter {
        u32 width{0}, height{0}, first{0}, last{~0u};
    };
    StageFilter m_stage_filter;
    std::vector<StageShot> m_stage_shots;
    [[nodiscard]] u32 get_private_data(Marshaler& m, Object& object);
    [[nodiscard]] u32 set_private_data(Marshaler& m, Object& object);
    [[nodiscard]] u32 set_private_data_interface(Marshaler& m, Object& object);
    [[nodiscard]] u32 set_name(Marshaler& m, Object& object);
    void drop_private_interfaces(Object& object);

    // -- device (d3d12_device.cpp) -----------------------------------------
    void device_method(Marshaler& m, Device& device, usize slot);
    /// What this device implements (d3d12_caps.hpp): only the tiers this
    /// frontend serves are switched on.
    [[nodiscard]] const CapsContext& caps();
    /// The resource-layout rules for this device, with the backend's
    /// placement-heap texture requirement.
    [[nodiscard]] const LayoutCaps& layout();
    /// Bytes and alignment the backend needs to place a texture of @p desc
    /// in a heap. False when it cannot be placed.
    [[nodiscard]] bool texture_placement(const ResourceDescription& desc,
                                         u64& size, u64& alignment,
                                         ::vitreo::graphics::BackendHeapStorage storage);
    /// Built once on first use, from any thread: GetResourceAllocationInfo*
    /// and GetCopyableFootprints* read them under the shared lock.
    std::unique_ptr<CapsContext> m_caps;
    std::unique_ptr<LayoutCaps> m_layout;
    std::once_flag m_caps_once;
    std::once_flag m_layout_once;

    // -- resources and heaps (d3d12_resource.cpp) --------------------------
    [[nodiscard]] bool read_heap_properties(GuestAddr address,
                                            HeapProperties& out) const;
    void write_heap_properties(GuestAddr address, const HeapProperties& p);
    [[nodiscard]] bool read_resource_desc(GuestAddr address, bool desc1,
                                          ResourceDescription& out) const;
    void write_resource_desc(GuestAddr address, const ResourceDescription& desc,
                             bool desc1);
    [[nodiscard]] HeapProperties resolve_custom(const HeapProperties& p) const;
    [[nodiscard]] static constexpr bool gpu_upload_heaps() {
        return GPU_UPLOAD_HEAP_SUPPORTED;
    }
    [[nodiscard]] bool cpu_visible(const HeapProperties& p) const;
    [[nodiscard]] ::vitreo::graphics::BackendHeapStorage
    heap_storage(const HeapProperties& p) const;
    /// A heap of @p size bytes (zero-filled, as Windows' are), with a GPU VA
    /// range and, when CPU-visible, its persistent guest mapping.
    [[nodiscard]] std::shared_ptr<Memory> allocate_memory(u64 size,
                                                          ::vitreo::graphics::BackendHeapStorage storage,
                                                          bool buffers_only,
                                                          bool write_watch = false);
    /// kernel32's virtual memory: write-watched heap mappings register there
    /// so GetWriteWatch sees them.
    VirtualMemoryManager* m_vmm{nullptr};
    /// ID3D12Device3::OpenExistingHeapFromAddress(1) (d3d12_resource.cpp).
    void open_existing_heap(Marshaler& m, Device& device, bool sized);
    /// The heap over [@p address, +@p size) of guest memory, committed
    /// read-write: CUSTOM / WRITE_BACK / L0, SHARED | SHARED_CROSS_ADAPTER |
    /// ALLOW_SHADER_ATOMICS. @p release runs once the GPU is done with it
    /// (or at once on failure).
    void open_existing_heap_over(Marshaler& m, Device& device, const char* api,
                                 GuestAddr address, u64 size, usize riid_index,
                                 GuestAddr out, std::function<void()> release);
    /// ID3D12Device3::OpenExistingHeapFromFileMapping (d3d12_resource.cpp).
    void open_existing_heap_from_mapping(Marshaler& m, Device& device);
    void retire_memory(Memory* memory);
    /// The same bytes as @p source under a new GPU VA (an opened shared heap
    /// or resource).
    [[nodiscard]] std::shared_ptr<Memory> alias_memory(
        const std::shared_ptr<Memory>& source);

    // -- shared NT handles (d3d12_sharing.cpp) ------------------------------
    /// What one shared heap, committed resource or fence carries to the
    /// objects OpenSharedHandle makes of it.
    struct SharedPayload;
    /// The process handle table (kernel32's), where the NT handles live.
    HandleTable* m_handle_table{nullptr};
    /// Live payloads by their nonce (SharedResourceObject::nonce).
    std::unordered_map<u64, std::weak_ptr<SharedPayload>> m_shared;
    u64 m_next_shared_nonce{1};
    void create_shared_handle(Marshaler& m);
    void open_shared_handle(Marshaler& m, Device& device);
    void open_shared_handle_by_name(Marshaler& m);
    /// Frontend teardown: payloads NT handles still hold let go of the
    /// frontend's memory.
    void detach_shared_payloads();
    /// A borrowed ordinary VA tree entry, reusable only while the current
    /// dirty snapshot is resolved under the frontend's replay lock.
    struct VaLookupMemo {
        ::vitreo::graphics::BackendBuffer* buffer{nullptr};
        u64 base{0};
        u64 size{0};
        u64 max_start_offset{0};
    };
    /// VA -> (buffer resource memory, offset in it). False when unmapped.
    [[nodiscard]] bool resolve_va(u64 va, u64 bytes, ::vitreo::graphics::BackendBuffer*& buffer,
                                  u64& offset, VaLookupMemo* memo = nullptr);
    /// Words from @p va to the end of the buffer resource that contains it
    /// (the heap's end when no resource does). 0 when @p va is unmapped.
    /// A root SRV/UAV has no NumElements; the resource is the view.
    [[nodiscard]] u32 buffer_words_from_va(u64 va) const;
    /// How the GPU writes the memory at a VA: not at all (an UPLOAD heap),
    /// noted in @c marks, or in ways nobody notes. The same holds from
    /// @c begin to @c end. The marks stay readable while the frontend lock is
    /// held shared.
    struct VaWrites {
        enum class Kind : u8 { None, Marked, Unmarked } kind{Kind::Unmarked};
        std::span<::vitreo::graphics::GpuWriteMark* const> marks{};
        u64 begin{0};
        u64 end{0};
    };
    [[nodiscard]] VaWrites writes_at(u64 va) const;
    /// Memory::spans, made again when a buffer came or went.
    [[nodiscard]] const BufferSpans& buffer_spans(const Memory& memory) const;
    /// @p variant 0 CreateHeap, 1 CreateHeap1, 2 ID3D12CompatibilityDevice::
    /// CreateSharedHeap.
    void create_heap(Marshaler& m, Device& device, int variant);
    /// @p variant 0..3 CreateCommittedResource..3, 4 ID3D12CompatibilityDevice::
    /// CreateSharedResource.
    void create_committed_resource(Marshaler& m, Device& device,
                                   int variant);
    void create_placed_resource(Marshaler& m, Device& device, int variant,
                                const ResourceDescription* shared_desc = nullptr);
    [[nodiscard]] bool try_create_placed_resource(Marshaler& m, Device& device, int variant);
    /// CreateHeap / CreateHeap1 and CreateCommittedResource{,1,2,3} beside
    /// recording and replay, under the Shared lock. False, with nothing done
    /// and no guest memory written, for the calls that need the exclusive one.
    [[nodiscard]] bool try_create_heap(Marshaler& m, Device& device, int variant);
    [[nodiscard]] bool try_create_committed_resource(Marshaler& m, Device& device, int variant);
    /// The device's pipeline creations and ID3D12PipelineLibrary's own calls,
    /// the same way.
    [[nodiscard]] bool try_shared_pipeline_call(Marshaler& m, usize table, usize slot);
    void create_reserved_resource(Marshaler& m, Device& device, int variant);
    /// The backend tile grid of a reserved resource. False (and an
    /// UNIMPLEMENTED line) when the backend cannot describe it.
    [[nodiscard]] bool build_reserved_tiles(Resource& resource, const char* api);
    /// A 64 KiB-aligned GPU VA for a reserved buffer, registered for
    /// resolve_va. The buffer object must already exist.
    void assign_reserved_va(Resource& resource);
    [[nodiscard]] const ReservedVa* reserved_span(u64 va) const;
    /// The heap's tile pool, created on first mapping and sized to the
    /// heap. Null when the backend has no tile pools.
    [[nodiscard]] std::shared_ptr<::vitreo::graphics::BackendTilePool> heap_tile_pool(
        Heap& heap);
    /// A sampler feedback map's storage: @p memory at @p offset (placed), or
    /// new memory (committed, @p memory null); header written, data zero.
    void create_feedback_view(Marshaler& m);
    /// ResolveSubresourceRegion ENCODE / DECODE_SAMPLER_FEEDBACK: validates
    /// and records (d3d12_replay_feedback.cpp).
    void record_feedback_transcode(CommandList& list, Recording& rec, Marshaler& m,
                                   Resource& d, u64 dst_serial, Resource& s,
                                   u64 src_serial, u32 mode);
    [[nodiscard]] u32 create_feedback_map(Resource& resource,
                                          std::shared_ptr<Memory> memory,
                                          u64 offset);
    [[nodiscard]] u32 create_resource_backend(Resource& resource,
                                              const ::vitreo::graphics::BackendHeap* heap,
                                              u64 heap_offset,
                                              bool cpu_visible);
    /// The CreateCommittedResource / CreatePlacedResource rules for @p desc
    /// in a heap of @p props (measured, a02 buffers / textures / placed):
    /// E_INVALIDARG with the reason logged, or S_OK. Normalises @p desc the
    /// way GetDesc reports it. @p clear_value is the guest D3D12_CLEAR_VALUE
    /// (0 for none); initial states are checked for committed resources only.
    [[nodiscard]] u32 validate_resource_desc(ResourceDescription& desc,
                                             const HeapProperties& props,
                                             u32 initial_state,
                                             GuestAddr clear_value,
                                             bool committed, const char* api);
    /// The enhanced-barrier creators' extra parameters (Device10
    /// CreateCommittedResource3 / CreatePlacedResource2 /
    /// CreateReservedResource2): the InitialLayout and the castable-format
    /// list (@p count entries at @p formats; a NULL array is no list,
    /// measured). E_INVALIDARG with the reason logged, or S_OK.
    [[nodiscard]] u32 layout_creation_error(ResourceDescription& desc,
                                            u32 initial_layout, u32 count,
                                            GuestAddr formats, const char* api);
    /// D3D12_HEAP_FLAGS rules of CreateHeap (@p heap_object) and of a
    /// committed resource's implicit heap.
    [[nodiscard]] u32 heap_flags_error(u32 flags, const HeapProperties& props,
                                       bool heap_object, const char* api);
    void heap_method(Marshaler& m, Heap& heap, usize slot);
    void resource_method(Marshaler& m, Resource& resource, usize slot);
    /// ID3D12Resource::WriteToSubresource / ReadFromSubresource.
    void cpu_subresource_copy(Marshaler& m, Resource& resource, bool write);
    std::map<u64, Memory*> m_va_ranges;
    /// Memories made under the Shared lock while replays read m_va_ranges,
    /// under m_staged_object_mutex; every VA in it lies above every VA in
    /// m_va_ranges. Merged with the staged objects.
    std::map<u64, Memory*> m_staged_va_ranges;
    std::atomic<bool> m_has_staged_va_ranges{false};
    /// The live memory with the greatest VA not above @p va, or null; and in
    /// @p next the VA of the one after it (0: none known).
    [[nodiscard]] const Memory* memory_from_va(u64 va, u64* next = nullptr) const {
        const auto after = m_va_ranges.upper_bound(va);
        if (next != nullptr) *next = after == m_va_ranges.end() ? 0u : after->first;
        if (after == m_va_ranges.end() &&
            m_has_staged_va_ranges.load(std::memory_order_acquire)) [[unlikely]] {
            std::lock_guard<std::mutex> hold(m_staged_object_mutex);
            const auto staged = m_staged_va_ranges.upper_bound(va);
            if (staged != m_staged_va_ranges.begin()) return std::prev(staged)->second;
        }
        return after == m_va_ranges.begin() ? nullptr : std::prev(after)->second;
    }
    /// Give @p memory the next free GPU VA range and list it; staged for a
    /// caller that holds the lock Shared.
    void place_memory(Memory& memory);
    /// Bumped whenever a memory leaves m_va_ranges (retire_memory, under the
    /// exclusive lock): a replay's VA range memo from before it is stale.
    /// VAs are never reused, so an added memory stales nothing.
    u64 m_va_retired{0};
    std::map<u64, ReservedVa*> m_reserved_vas;
    /// ResolveQueryData's ordering fence (d3d12_replay.cpp resolve_query):
    /// the CPU writes the results after the GPU has run the queries and
    /// signals it; the copy into the destination waits for it on the GPU.
    std::shared_ptr<::vitreo::graphics::BackendFence> m_resolve_fence;
    u64 m_resolve_value{0};
    [[nodiscard]] ::vitreo::graphics::BackendFence* resolve_fence() {
        if (!m_resolve_fence) m_resolve_fence = m_backend.create_fence(0);
        return m_resolve_fence.get();
    }
    /// A ResolveQueryData into a READBACK buffer. Only the CPU can read that
    /// (Learn, D3D12_HEAP_TYPE_READBACK: its resources stay COPY_DEST), and
    /// only after a fence the queue signals behind the resolve. So the GPU
    /// does not wait for the CPU to write the values, as it must for a buffer
    /// it reads itself: they are written once the work before that signal has
    /// completed, and the signal follows them (queue_signal) where the CPU
    /// sees it. Another queue goes on behind it without them. Replay lock.
    struct DeferredResolve {
        std::vector<QueryHeap::Slot> sources;
        u32 words{1};       ///< UINT64s per query
        bool binary{false}; ///< BINARY_OCCLUSION: 0 or 1
        u8* host{nullptr};
        std::shared_ptr<::vitreo::graphics::BackendHeap> memory;  ///< @c host's
        const ::vitreo::graphics::BackendBuffer* buffer{nullptr};
    };
    std::vector<DeferredResolve> m_deferred_resolves;
    /// The resolve fence value that follows the newest deferred values handed
    /// to finish_resolves.
    u64 m_resolves_handed{0};
    /// The same, handed while an independent queue's work was recorded, or
    /// before a signal such a queue waited for.
    u64 m_independent_resolves_handed{0};
    /// Buffers with deferred values not yet written, and the resolve fence
    /// value that follows them (0: not handed to finish_resolves yet).
    std::vector<std::pair<const ::vitreo::graphics::BackendBuffer*, u64>> m_resolve_targets;
    /// Where the CPU writes @p r's bytes when only it reads them (a READBACK
    /// buffer), else null.
    [[nodiscard]] static u8* readback_host(const Resource& r);
    /// Replay of ResolveQueryData into a READBACK buffer, now that everything
    /// before it is recorded.
    void defer_resolve(const cmd::ResolveQuery& c);
    /// Deferred values the CPU has not written yet.
    [[nodiscard]] bool resolves_unfinished();
    /// A Signal of the queue whose work is being recorded follows values not
    /// written yet. Those of normal queues do not hold back an independent
    /// one's.
    [[nodiscard]] bool signal_follows_resolves();
    /// Write the deferred values once @p completion (everything submitted so
    /// far) is done, then raise @p fence to @p value (null: nothing).
    void finish_resolves(std::shared_ptr<::vitreo::graphics::GpuCompletion> completion,
                         std::shared_ptr<::vitreo::graphics::BackendFence> fence = {},
                         u64 value = 0);
    /// Before the GPU writes @p buffer: it waits until deferred values there
    /// are written, which come first.
    void order_after_resolves(const ::vitreo::graphics::BackendBuffer* buffer);
    u64 m_next_va{0x0000010000000000ull};
    GuestAddr m_guest_map_hint{0x20000000ull};
    /// Orders the search for a guest range and its mapping (allocate_memory).
    std::mutex m_guest_map_mutex;

    // -- descriptors (d3d12_descriptor.cpp) ---------------------------------
    [[nodiscard]] u32 descriptor_increment() const { return 32u; }
    void create_descriptor_heap(Marshaler& m, Device& device);
    void descriptor_heap_method(Marshaler& m, DescriptorHeap& heap, usize slot);
    /// The record a CPU descriptor handle names, or null.
    [[nodiscard]] Descriptor* cpu_descriptor(GuestAddr handle,
                                             DescriptorHeap** heap = nullptr);
    /// The heap and first index a GPU descriptor handle names, or null.
    [[nodiscard]] DescriptorHeap* gpu_descriptor(u64 handle, u32& index);
    void create_view(Marshaler& m, DescriptorType type);
    void create_sampler(Marshaler& m, bool desc2);
    void copy_descriptors(Marshaler& m);
    void copy_descriptors_simple(Marshaler& m);
    [[nodiscard]] bool read_sampler(GuestAddr address, bool desc2,
                                    SamplerState& out) const;
    /// CopyDescriptors of a few descriptors, each a range of its own, to one
    /// range in another heap. False: the call is not one of those, and
    /// nothing was copied.
    [[nodiscard]] bool copy_few_descriptors(GuestAddr dest_start, GuestAddr dest_size,
                                            u32 count, GuestAddr src_starts, u32 heap_type);
    std::map<GuestAddr, DescriptorHeap*> m_cpu_heaps;
    /// The heaps of m_cpu_heaps by the 64 KB a handle lies in, counted from
    /// where their ranges are placed, for ranges within the first
    /// kIndexedHandleParts: an app may have a thousand heaps, and every copy
    /// looks up each of its handles. Changes with m_cpu_heaps.
    static constexpr usize kIndexedHandleParts = usize{1} << 16u;
    std::vector<DescriptorHeap*> m_cpu_heap_parts;
    /// Enter @p heap in the index, or take it out.
    void index_cpu_heap(DescriptorHeap& heap, bool live);
    std::map<u64, DescriptorHeap*> m_gpu_heaps;
    u64 m_next_gpu_handle{0x0000200000000000ull};

    // -- pipelines (d3d12_pipeline.cpp) ------------------------------------
    void create_root_signature(Marshaler& m, Device& device);
    /// The three PSO creators. @p first is the index of the desc parameter
    /// (riid and ppv follow it). With @p capture, the built pipeline is moved
    /// there instead of being handed out (ID3D12PipelineLibrary's Load*).
    void create_graphics_pipeline_state(
        Marshaler& m, Device& device, usize first = 1,
        std::unique_ptr<PipelineState>* capture = nullptr);
    void create_compute_pipeline_state(
        Marshaler& m, Device& device, usize first = 1,
        std::unique_ptr<PipelineState>* capture = nullptr);
    void create_pipeline_state(
        Marshaler& m, Device& device, usize first = 1,
        std::unique_ptr<PipelineState>* capture = nullptr);
    /// The guest addresses of a pipeline's parts, from a desc struct or a
    /// pipeline state stream (0: absent).
    struct PipelineSource {
        GuestAddr root{0};
        GuestAddr vs{0}, ps{0}, ds{0}, hs{0}, gs{0}, cs{0}, as{0}, ms{0};
        GuestAddr so_declaration{0};
        u32 stream_output_entries{0};
        GuestAddr so_strides{0};
        u32 so_num_strides{0};
        u32 so_rasterized_stream{0};
        GuestAddr cached_blob{0};
        GuestAddr cached_size{0};
        /// D3D12_VIEW_INSTANCING_DESC.
        bool view_instancing_present{false};
        u32 view_instances{0};
        GuestAddr view_locations{0};
        u32 view_flags{0};
        /// `root` resolved under the frontend lock (resolve_pipeline_root),
        /// so build_pipeline reads no frontend object: the layout, and the
        /// blob hash pipeline_digest mixes in when it names a live root
        /// signature.
        bool root_resolved{false};
        bool root_live{false};
        std::shared_ptr<const RootLayout> root_layout;
        u64 root_blob_hash{0};
    };
    /// One pipeline creation's refusal report (d3d12_pipeline_refusal.cpp).
    /// Open for the whole Create*PipelineState call: when the call returns a
    /// failure HRESULT, its recorded reasons (every d3d12_diag / refuse /
    /// unimplemented line of the call) are logged in one
    /// `<api>: refused 0x... : <reasons>` VITREO_D3D12_DIAG line, and with
    /// VITREO_D3D12_DUMP_REFUSED the description, the stream, the root
    /// signature blob and every shader blob are written beside the reason.
    class PipelineRefusalScope {
    public:
        PipelineRefusalScope(Frontend& frontend, Marshaler& m, const char* api);
        ~PipelineRefusalScope();
        PipelineRefusalScope(const PipelineRefusalScope&) = delete;
        PipelineRefusalScope& operator=(const PipelineRefusalScope&) = delete;
        /// The D3D12_*_PIPELINE_STATE_DESC / D3D12_PIPELINE_STATE_STREAM_DESC.
        GuestAddr desc{0};
        u64 desc_size{0};
        /// A pipeline state stream's subobject bytes.
        GuestAddr stream{0};
        u64 stream_size{0};
        /// The shaders and root signature, once the description is read.
        const PipelineSource* src{nullptr};
        /// D3D12_INPUT_LAYOUT_DESC, once read (VITREO_D3D12_DUMP_PSOS).
        GuestAddr input_elements{0};
        u32 input_element_count{0};

    private:
        /// One guest range a dump records (encode_regions).
        static constexpr u32 kRegionData = 0;
        static constexpr u32 kRegionPointers = 1;  // holds guest pointers
        struct Region {
            GuestAddr at;
            u32 kind;
            std::vector<u8> bytes;
        };
        void dump(u32 hr, const std::string& reasons, const char* dir);
        void collect_regions(const std::vector<u8>& desc_bytes,
                             const std::vector<u8>& stream_bytes,
                             std::vector<Region>& regions) const;
        [[nodiscard]] std::vector<u8> encode_regions(
            const std::vector<Region>& regions) const;
        Frontend& m_frontend;
        Marshaler& m_m;
        const char* m_api;
        /// The enclosing scope's reasons (a library Load* runs a creator).
        std::string m_saved;
    };
    /// Build the render pipeline @p pso's plain draws use, with the strides
    /// taken from each draw (PipelineState::dynamic_variant); where the
    /// backend cannot, compile the shader functions its first plain draw
    /// will form one from (GraphicsBackendDevice::
    /// precompile_pipeline_functions). Outside the lock.
    /// @p keep: hold on to the pipelines (PipelineState::draw_pipelines_kept).
    /// @p urgent: a frame waits for it, so the build pool's other threads take
    /// a part each.
    void precompile_draw_functions(PipelineState& pso, bool keep, bool urgent);
    /// The same for a vertex shader with cull distances: every pipeline its
    /// list draws choose from (Replayer::draw_view).
    void precompile_cull_variants(PipelineState& pso, bool keep, bool urgent);
    /// Compile the Metal function of @p shader alone, a pixel or a compute
    /// shader, for the pipelines that are formed with it.
    void precompile_function(const CompiledShader& shader);
    /// The plain draws' render pipeline with strides from the draw.
    [[nodiscard]] bool precompile_dynamic_variant(PipelineState& pso, bool keep);
    /// Queue @p pso's backend compile (its precompile_draw_functions, or a
    /// compute pipeline's Metal pipeline) on the build pool. True when an
    /// earlier run of the program used the pipeline. @p waited_for:
    /// BuildPool::finish_at_creation follows.
    bool defer_backend_build(PipelineState& pso, bool waited_for);
    /// Run @p pso's pending backend compile on this thread, or wait for the
    /// worker running it. Every reader of the backend pipelines calls this
    /// first; it never takes the frontend lock.
    void ensure_backend_built(PipelineState& pso);
    /// A recording binds @p pso: move a pending compile of it ahead of the
    /// backlog and remember it on @p rec.
    void note_pipeline_use(Recording& rec, PipelineState& pso);
    /// ExecuteCommandLists: wait, with the frontend lock released, for the
    /// compiles @p lists bound while still pending. False when the lock
    /// could not be released (the replay then builds them itself).
    void wait_for_list_builds(const std::vector<std::shared_ptr<const Recording>>& lists);
    /// The deferred compile itself (pool worker or ensure_backend_built).
    void run_backend_build(PipelineState& pso, bool urgent = false);
    /// run_backend_build for a build the caller has made Running, to Done.
    void finish_claimed_build(PipelineState& pso, DeferredPipelineBuild& build, bool urgent);
    /// In place of finish_claimed_build, for a pipeline nobody has asked for
    /// when Metal's cache has no room left for it: compiles its libraries,
    /// which Vitreo keeps itself, and nothing Metal would throw away. The
    /// build is Queued again, for the pipeline's first use, unless a list
    /// bound the pipeline meanwhile.
    void store_libraries(PipelineState& pso, DeferredPipelineBuild& build);
    /// finish_compute_pipeline's Metal step.
    [[nodiscard]] u32 compile_compute_backend(PipelineState& pso, const char* api);
    /// Look up @p src.root (under the lock) for build_pipeline.
    void resolve_pipeline_root(PipelineSource& src);
    /// Phases (b) and (c) of a pipeline creation: build @p pso outside the
    /// frontend lock when this thread holds it once (else under it), then
    /// relock. E_INVALIDARG when the device it was created on died meanwhile.
    [[nodiscard]] u32 build_pipeline_unlocked(PipelineSource& src,
                                              PipelineState& pso,
                                              const char* api);
    /// Read the view instancing description into @p pso.
    [[nodiscard]] u32 read_view_instancing(const PipelineSource& src,
                                           PipelineState& pso,
                                           const char* api);
    /// Build views 1.. of a view-instanced @p pso (PipelineState::views).
    [[nodiscard]] u32 build_view_pipelines(const PipelineSource& src,
                                           PipelineState& pso,
                                           const char* api);
    /// The translation parameters of the pipeline this thread is building.
    /// Per thread: pipelines are built outside the frontend lock
    /// (create_*_pipeline_state), several at once, and a draw-time variant
    /// translates on the queue's thread meanwhile.
    struct BuildScratch {
        /// The SV_ViewID the shaders compile_shader translates are built for.
        u32 view_id{0};
        /// PipelineState::vi_first of the view-instanced pipeline being
        /// built (its views take view 0's).
        u32 vi_first{0};
        /// The mesh layout's ps_primitive_split for the pixel shader being
        /// translated (DxbcTranslationOptions::pixel_primitive_split).
        std::array<u8, 32> primitive_split{};
        /// The pipeline whose backend compile build_pipeline leaves to the
        /// build pool (build_pipeline_unlocked); null builds it inline.
        const PipelineState* defer_backend_for{nullptr};
        /// store_libraries: no Metal pipeline is made, make_render_variant
        /// returns null and says here that it has seen to the libraries.
        bool libraries_only{false};
        bool libraries_stored{false};
    };
    [[nodiscard]] static BuildScratch& build_scratch();
    /// The first stage of @p src that reads SV_ViewID (kVi*).
    [[nodiscard]] u32 view_instancing_split(const PipelineSource& src, bool mesh);
    /// The vertex capture and the pass-through an adjacency draw with no
    /// geometry shader draws through (PipelineState::adjacency_msl).
    [[nodiscard]] u32 ensure_vertex_replay(PipelineState& pso);
    /// Compile the shaders, resolve the root signature and build the backend
    /// pipeline of @p pso (whose graphics state, flags and `compute` are
    /// already read).
    [[nodiscard]] u32 build_pipeline(const PipelineSource& src,
                                     PipelineState& pso, const char* api);
    /// D3D12_STREAM_OUTPUT_DESC. S_OK stores it on @p pso. A declaration
    /// the shader cannot stream is E_INVALIDARG. Domain-shader stream
    /// output, which the shared repack cannot express, is E_NOTIMPL.
    [[nodiscard]] u32 accept_stream_output(const PipelineSource& src,
                                           PipelineState& pso, const char* api);
    [[nodiscard]] bool shader_present(GuestAddr bytecode_struct);
    /// The digest GetCachedBlob hands out for @p pso.
    [[nodiscard]] u64 pipeline_digest(const PipelineState& pso,
                                      const PipelineSource& src);
    /// Whether @p root binds every register @p shader declares, for a stage
    /// of @p visibility (D3D12_SHADER_VISIBILITY; all for compute).
    [[nodiscard]] static bool root_covers(const RootLayout& root,
                                          const CompiledShader& shader,
                                          u32 visibility);
    [[nodiscard]] u32 read_input_layout(Marshaler& m, GuestAddr elements,
                                        u32 element_count,
                                        GraphicsState& state);
    [[nodiscard]] u32 read_shader_bytes(GuestAddr bytecode_struct,
                                        std::vector<u8>& out);
    /// A DXIL (shader model 6) container in @p bytes is replaced by its
    /// shader model 5.1 lowering (graphics/shaders/dxil_to_dxbc.hpp), so
    /// every later stage reads DXBC. E_INVALIDARG for an unsigned or
    /// malformed container, or one using what the lowering refuses.
    [[nodiscard]] u32 lower_dxil(std::vector<u8>& bytes);
    /// Translate @p bytecode (empty: no shader). @p root, when known, sizes
    /// SM 5.1 unbounded arrays.
    /// The output-merger logic op a pixel shader variant performs itself
    /// (DxbcTranslationOptions::logic_op): Metal has none.
    struct LogicOpVariant {
        /// The one op every target uses when `per_target` is false.
        u32 op{0};
        u32 targets{0};
        std::array<std::array<u32, 4>, 8> component_masks{};
        /// IndependentBlendEnable named different D3D12_LOGIC_OP values.
        /// `ops[n]` is target n's op; the shader applies it to o#n only.
        bool per_target{false};
        std::array<u32, 8> ops{};
        bool operator==(const LogicOpVariant&) const = default;
    };
    [[nodiscard]] u32 logic_op_variant(const GraphicsState& state,
                                       LogicOpVariant& out, const char* api);
    /// Options a draw-time variant adds to compile_shader's translation.
    struct ShaderVariantOptions {
        /// Fragment: count PSInvocations into the statistics record
        /// (DxbcTranslationOptions::count_pixel_invocations).
        bool count_pixel_invocations{false};
        /// Fragment behind a mesh shader: SV_PrimitiveID is the mesh
        /// shader's per-primitive output
        /// (DxbcTranslationOptions::primitive_id_varying).
        bool primitive_id_varying{false};
        /// Fragment: the pipeline rasterizes lines
        /// (DxbcTranslationOptions::line_barycentrics).
        bool line_barycentrics{false};
        /// Vertex: rasterize as usual and also write every output,
        /// draw-relative, into the capture buffer
        /// (capture_rasterized_vertex_outputs + capture_draw_relative).
        bool capture_rasterized{false};
        /// Vertex input specialisation (as pipeline_variant's).
        u32 vertex_input_unpack_uint1010102{0};
        std::array<u8, 32> vertex_input_component_types{};
        bool vertex_pulling{false};
        std::array<::vitreo::graphics::VertexPullElement, 32> vertex_pull{};
        /// Vertex: DxbcTranslationOptions::vertex_direct.
        bool vertex_direct{false};
        /// Vertex: cull SV_CullDistance in the draw over a list of this
        /// many vertices per primitive
        /// (DxbcTranslationOptions::vertex_cull_corner_vertices).
        u32 vertex_cull_corner_vertices{0};
        bool vertex_cull_prove_instance{false};
        bool vertex_cull_share_peers{false};
        bool vertex_cull_pad_peers{false};
        bool vertex_cull_own_position{false};
        bool vertex_cull_instance_prepass{false};
        bool vertex_cull_instance_args{false};
        bool vertex_cull_original_start{false};
        bool vertex_cull_instance_flags{false};
        bool vertex_cull_private_distances{false};
        bool* vertex_cull_instance_invariant{nullptr};
        bool* vertex_cull_peers_emitted{nullptr};
        /// The cull index pass (DxbcTranslationOptions::vertex_cull_index_pass).
        bool vertex_cull_index_pass{false};
        /// The instanced index pass's draw
        /// (DxbcTranslationOptions::vertex_cull_decode_draw).
        bool vertex_cull_decode_draw{false};
        /// Out: the captured registers in record order.
        std::vector<u32>* capture_registers{nullptr};
        /// Fragment: the SV_Target locations with a colour attachment
        /// (color_output_mask); the others are not written
        /// (MslCompileOptions::fragment_output_mask).
        u32 color_output_mask{0xFFFFFFFFu};
        /// Fragment: SV_Target1 is the second blend source of RT0.
        bool dual_source_blending{false};
        /// Fragment: one sample a pixel (MslCompileOptions::single_sample).
        bool single_sample{false};
    };
    [[nodiscard]] u32 compile_shader(std::vector<u8> bytecode,
                                     ::vitreo::graphics::ShaderStage stage,
                                     CompiledShader& out, const char* api,
                                     const RootLayout* root,
                                     u32 visibility_stage,
                                     const LogicOpVariant* logic = nullptr,
                                     const ShaderVariantOptions* variant =
                                         nullptr,
                                     const ::vitreo::graphics::RasterEmulationOptions*
                                         raster = nullptr,
                                     const ::vitreo::graphics::MeshStageLayout* mesh =
                                         nullptr,
                                     u32 mesh_payload_words = 0);
    /// The options a pipeline's creation translates its pixel shader with
    /// (of ShaderVariantOptions; the others belong to draw-time variants).
    struct FragmentOptions {
        bool primitive_id_varying{false};
        bool line_barycentrics{false};
        bool dual_source_blending{false};
        bool single_sample{false};
        u32 color_output_mask{0xFFFFFFFFu};
        LogicOpVariant logic{};
        bool operator==(const FragmentOptions&) const = default;
    };
    /// compile_shader for a stage that no mesh layout and no raster
    /// emulation changes. The pipelines with the same bytecode, root
    /// signature and options share one record, and only the first of them
    /// translates it. @p fragment is null for the other stages. A vertex
    /// shader reads through its draw's record unless @p general_vertex.
    [[nodiscard]] u32 shared_shader(std::vector<u8> bytecode,
                                    ::vitreo::graphics::ShaderStage stage,
                                    ShaderRef& out, const char* api,
                                    const std::shared_ptr<const RootLayout>& root,
                                    u32 visibility_stage,
                                    const FragmentOptions* fragment = nullptr,
                                    bool general_vertex = false);
    /// PipelineState::general_vertex of @p pso; null when its vertex shader
    /// does not translate.
    [[nodiscard]] PipelineState* general_vertex_pipeline(PipelineState& pso);
    /// Fills PipelineState::capture: the vertex shader translated to write
    /// its outputs to a buffer, one record for the pipelines that share the
    /// vertex shader.
    [[nodiscard]] u32 capture_vertex_shader(PipelineState& pso, const char* api);
    /// Everything the translation of a shared record depends on.
    struct ShaderKey {
        ::vitreo::graphics::ShaderStage stage{};
        bool capture{false};  ///< capture_vertex_shader's
        bool general_vertex{false};
        u32 visibility{0};
        u32 view_id{0};
        std::array<u8, 32> primitive_split{};
        FragmentOptions fragment{};
        SharedBytes bytecode;
        std::shared_ptr<const RootLayout> root;
        [[nodiscard]] bool same(const ShaderKey& other) const;
        [[nodiscard]] u64 hash() const;
    };
    struct SharedShader {
        ShaderKey key;
        CompiledShader shader;
    };
    /// The live records by ShaderKey::hash. A record lives as long as a
    /// pipeline holds it; the entries of dead ones are swept now and then.
    struct SharedShaders {
        std::mutex mutex;
        std::unordered_map<u64, std::vector<std::weak_ptr<const SharedShader>>> buckets;
        usize inserts{0};
        [[nodiscard]] std::shared_ptr<const SharedShader> find(u64 hash, const ShaderKey& key);
        /// @p out becomes the live record of @p key, or a new one that
        /// @p translate fills.
        [[nodiscard]] u32 share(ShaderKey key, ShaderRef& out,
                                const std::function<u32(CompiledShader&)>& translate);
    };
    SharedShaders m_shared_shaders;
    /// The amplification and mesh shaders of a mesh pipeline (DXIL only),
    /// validated and compiled against the pixel shader's input signature
    /// (d3d12_pipeline_mesh.cpp).
    [[nodiscard]] u32 compile_mesh_stages(const PipelineSource& src,
                                          PipelineState& pso,
                                          std::vector<u8> ms_bytes,
                                          const std::vector<u8>& ps_bytes,
                                          const char* api);
    /// The Metal object + mesh pipeline of a compiled mesh pipeline.
    [[nodiscard]] u32 finish_mesh_pipeline(PipelineState& pso, const char* api);
    /// Its PIPELINE_STATISTICS variant, built on first use; null when it
    /// cannot be built.
    [[nodiscard]] ::vitreo::graphics::BackendPipeline* mesh_statistics_pipeline(PipelineState& pso);
    /// ViewInstancingTier 3 variants of a mesh pipeline (kMeshView*), the
    /// counting one with @p statistics; null when one cannot be built.
    [[nodiscard]] ::vitreo::graphics::BackendPipeline* mesh_view_pipeline(PipelineState& pso, u32 kind,
                                                                bool statistics);
    /// @p object: -1 the pipeline's amplification shader decides, 0 none,
    /// 1 @p as_msl; @p payload_bytes 0: the amplification payload's.
    [[nodiscard]] std::unique_ptr<::vitreo::graphics::BackendPipeline> make_mesh_pipeline(
        const PipelineState& pso, const std::string& ms_msl, const std::string& as_msl,
        const std::string& fragment_msl, u64 cache_key, int object = -1,
        u32 payload_bytes = 0);
    [[nodiscard]] u32 finish_graphics_pipeline(PipelineState& pso,
                                               const char* api);
    [[nodiscard]] u32 finish_compute_pipeline(PipelineState& pso,
                                              const char* api);
    [[nodiscard]] ::vitreo::graphics::BackendPipeline* pipeline_variant(
        PipelineState& pso,
        const std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides,
        bool statistics = false);
    /// pipeline_variant's pipeline for @p strides, not cached; @p dynamic
    /// builds it with BackendPipelineDesc::dynamic_vertex_strides (strides
    /// unused) and records the streams it reads in pso.dynamic_stream_mask.
    enum class InstanceCullPass { None, Produce, Consume, ProduceArgs, ConsumeArgs };
    [[nodiscard]] std::unique_ptr<::vitreo::graphics::BackendPipeline> make_render_variant(
        PipelineState& pso,
        const std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides,
        bool statistics, bool dynamic, u32 corner_vertices = 0,
        bool cull_index = false, bool cull_decode = false,
        bool native_instance_cull = false, bool share_cull_peers = false,
        bool pad_cull_peers = false, InstanceCullPass instance_cull = InstanceCullPass::None);
    [[nodiscard]] std::pair<::vitreo::graphics::BackendPipeline*,
                            ::vitreo::graphics::BackendPipeline*>
    instance_cull_variants(PipelineState& pso, bool indirect = false);
    [[nodiscard]] ::vitreo::graphics::BackendPipeline* native_instance_cull_variant(PipelineState& pso);
    /// The instanced cull index pass's draw pipeline
    /// (DxbcTranslationOptions::vertex_cull_decode_draw). Null when it cannot
    /// be built.
    [[nodiscard]] ::vitreo::graphics::BackendPipeline* cull_decode_variant(PipelineState& pso);
    /// A cull-distance vertex shader's cull INDEX pass pipeline
    /// (DxbcTranslationOptions::vertex_cull_index_pass; rasterization off):
    /// writes a triangle list's surviving indexes for the ordinary indexed
    /// draw. Null when it cannot be built.
    [[nodiscard]] ::vitreo::graphics::BackendPipeline* cull_index_variant(PipelineState& pso);
    /// A cull-distance vertex shader's pipeline that culls in the draw
    /// (PipelineState::VertexCullProgram::corner_variants) for a list of
    /// @p corner_vertices-vertex primitives; null when it cannot be built.
    [[nodiscard]] ::vitreo::graphics::BackendPipeline* corner_variant(
        PipelineState& pso,
        u32 corner_vertices, bool share_peers, bool pad_peers = false);
    /// vitreo_stats_* (graphics/shaders/pipeline_stats.hpp) and
    /// vitreo_ia_resolve (ia_resolve.hpp), built on first use; null when the
    /// backend cannot build them.
    [[nodiscard]] ::vitreo::graphics::BackendComputePipeline* statistics_kernel(
        const char* entry_point);
    [[nodiscard]] ::vitreo::graphics::BackendComputePipeline* ia_resolve_kernel();
    std::unordered_map<std::string,
                       std::unique_ptr<::vitreo::graphics::BackendComputePipeline>>
        m_stats_kernels;
    std::unique_ptr<::vitreo::graphics::BackendComputePipeline> m_ia_resolve;
    /// vitreo_ia_replicate (ia_resolve.hpp), built on first use.
    [[nodiscard]] ::vitreo::graphics::BackendComputePipeline* ia_replicate_kernel();
    std::unique_ptr<::vitreo::graphics::BackendComputePipeline> m_ia_replicate;
    /// vitreo_ia_cut_rewrite (ia_cut_rewrite.hpp), built on first use.
    [[nodiscard]] ::vitreo::graphics::BackendComputePipeline* ia_cut_kernel();
    std::unique_ptr<::vitreo::graphics::BackendComputePipeline> m_ia_cut;
    /// The kernel that splits an indirect DispatchMesh into device-staging
    /// chunks (d3d12_replay_mesh.cpp).
    std::unique_ptr<::vitreo::graphics::BackendComputePipeline> m_mesh_chunk_resolve;
    /// Capacities of a GPU-assembled statistics draw: captured vertex
    /// records (an indexed draw's index values are unknown to the CPU) and
    /// primitives (an indirect draw's count). A draw past either is flagged
    /// unmeasured by the kernels; the resolve it left raises them for the
    /// next draw once its GPU work has completed.
    u32 m_stats_record_capacity{1u << 16};
    u32 m_stats_primitive_capacity{1u << 16};
    struct StatsFeedback {
        std::shared_ptr<::vitreo::graphics::BackendBuffer> resolved;
        u64 generation{0};
    };
    std::vector<StatsFeedback> m_stats_feedback;
    /// Vertex records a GPU-assembled geometry / tessellation draw
    /// (ExecuteIndirect) captures; its primitives are bounded by the same
    /// and by the passes' size limit. A draw needing more is dropped whole
    /// (vitreo_ia_resolve's overflow flag), and the resolve it left raises
    /// this for the next draws once its GPU work has completed
    /// (poll_lowered_feedback). The CPU never waits for it.
    std::atomic<u32> m_lowered_record_capacity{1u << 16};
    /// The bytes one GPU-assembled cull-distance pass may size its capture
    /// records (and, at 16 bytes each, its primitives) for. A direct draw
    /// needing more runs as consecutive slices of its instances, each its
    /// own pass of at most this size (view_draw_gpu_assembled).
    u64 m_lowered_pass_bytes{64ull << 20};
    /// Draws that culled SV_CullDistance in their own vertex stage
    /// (Replayer::cull_in_draw_vertices); read by tests.
    std::atomic<u64> m_cull_in_draw_draws{0};
    /// Held while a shared kernel or target is made on first use.
    std::recursive_mutex m_variant_mutex;
    /// Held while @p pso's variant maps are read or extended
    /// (pipeline_variant, corner_variant, cull_index_variant,
    /// capture_variant, passthrough_variant): parallel-replay workers draw
    /// with one pipeline at once. A compile runs under it, so pipelines
    /// share a lock only by chance. Taken before m_variant_mutex.
    [[nodiscard]] std::recursive_mutex& variant_mutex(const PipelineState& pso) {
        return m_variant_mutexes[pso.serial % m_variant_mutexes.size()];
    }
    std::array<std::recursive_mutex, 61> m_variant_mutexes;
    /// Pipelines whose cull distances are constant within an instance, by the
    /// variant this run's draws first asked them for: the native indexed draw,
    /// and the per-corner one that lists without an index buffer or with
    /// indirect arguments take instead (precompile_cull_variants).
    std::atomic<u32> m_native_culls_drawn{0};
    std::atomic<u32> m_corner_culls_drawn{0};
    /// Draws culled by the cull index pass and drawn indexed
    /// (Replayer::cull_index_scratch); read by tests.
    std::atomic<u64> m_cull_index_draws{0};
    /// GPU-private scratch the passes of GPU-assembled cull-distance draws
    /// take their primitive ids and captured records from: bump-allocated
    /// from 32 MiB chunks, a chunk reused once the GPU has finished every
    /// generation that used it. A draw no longer allocates (and Metal no
    /// longer keeps alive until its command buffer completes) buffers of
    /// its own, so the scratch held is what the frames in flight need.
    struct LoweredScratchChunk {
        std::unique_ptr<::vitreo::graphics::BackendHeap> heap;
        u64 size{0};
        u64 used{0};
        u64 generation{0};
    };
    struct LoweredScratchPool {
        std::vector<LoweredScratchChunk> chunks;
        usize current{~usize{0}};
    };
    /// One pool a stream, [1] for lists recorded with m_independent_work: a
    /// rewound chunk is safe behind the work of its own stream only.
    std::array<LoweredScratchPool, 2> m_lowered_scratch;
    std::mutex m_lowered_scratch_mutex;
    /// Read-only source tiles for buffer ClearUnorderedAccessView* clears
    /// whose element is not one repeated byte: a tile holds the element
    /// repeated, and a clear is copies from it, so a clear allocates no
    /// buffer. Only ever read by the GPU, so a tile is shared by every
    /// recording; a few patterns recur (engine clear values), the oldest
    /// is dropped past kClearPatternTiles (the queue retains its Metal
    /// buffer while a recorded copy still reads it).
    struct ClearPatternTile {
        std::array<u8, 16> element{};
        u8 size{0};
        u64 bytes{0};
        std::unique_ptr<::vitreo::graphics::BackendBuffer> tile;
    };
    static constexpr usize kClearPatternTiles = 64;
    static constexpr u64 kClearPatternTileBytes = 64 * 1024;
    std::vector<ClearPatternTile> m_clear_pattern_tiles;
    std::mutex m_clear_pattern_tiles_mutex;
    /// @p bytes of that scratch (256-byte aligned) for work being recorded
    /// now; false when the backend tracks no generations or the memory
    /// cannot be had (the caller allocates its own then).
    bool lowered_scratch(u64 bytes, ::vitreo::graphics::BackendBuffer*& buffer, u64& offset);
    /// Every allocation made so far has been read by work already recorded
    /// (no prepared draw is waiting): the scratch is handed out again from
    /// the start. The chunks are hazard-tracked, so a later write waits for
    /// those reads on the GPU; the memory held is what one hoist window (or
    /// one draw) needs, not what a frame's draws need together.
    void lowered_scratch_rewind();
    /// The same for a list translated at Close, on any thread. Its lowered
    /// draws take the memory from the start, as those of every other such
    /// list do: @p at is how far this one is. The lists run one after the
    /// other in the stream of normal queues, and hazard tracking orders them.
    struct TranslatedScratch {
        usize chunk{0};
        u64 used{0};
    };
    bool translated_scratch(TranslatedScratch& at, u64 bytes,
                            ::vitreo::graphics::BackendBuffer*& buffer, u64& offset);
    /// Only added to; guarded by m_lowered_scratch_mutex.
    std::vector<LoweredScratchChunk> m_translated_scratch;
    /// The control blocks a lowered draw starts from CPU words (its hull
    /// controls, tessellation block and draw arguments): kLoweredSmallBytes
    /// each, reused once the GPU has finished the last list recorded while a
    /// draw held it. An MTLBuffer of its own for each cost as much CPU as
    /// recording the draw.
    static constexpr usize kLoweredSmallBytes = 256;
    static constexpr usize kLoweredSmallKept = 1024;
    struct LoweredSmall {
        std::unique_ptr<::vitreo::graphics::BackendBuffer> buffer;
        u64 generation{0};
    };
    /// Oldest release first.
    std::deque<LoweredSmall> m_lowered_small;
    std::mutex m_lowered_small_mutex;
    /// An idle block holding @p data (@p bytes of it, zeros after; all zeros
    /// for null), or a new one. Null when the backend cannot make it.
    [[nodiscard]] std::unique_ptr<::vitreo::graphics::BackendBuffer> take_lowered_small(
        const void* data, usize bytes);
    /// Blocks no later recording names; clears @p blocks.
    void return_lowered_small(
        std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& blocks);
    /// The resolves of lowered draws whose GPU work may still run. Translate
    /// workers add to it: guarded by m_lowered_feedback_mutex.
    std::vector<StatsFeedback> m_lowered_feedback;
    std::mutex m_lowered_feedback_mutex;
    /// Read @p resolved once recording generation @p generation has completed.
    void add_lowered_feedback(std::shared_ptr<::vitreo::graphics::BackendBuffer> resolved,
                              u64 generation);
    /// Retire m_lowered_feedback entries whose GPU work has completed.
    void poll_lowered_feedback();
    /// vitreo_indirect_count (indirect_count.hpp), built on first use.
    [[nodiscard]] ::vitreo::graphics::BackendComputePipeline* indirect_count_kernel();
    std::unique_ptr<::vitreo::graphics::BackendComputePipeline> m_indirect_count;
    /// A capture header of {0, 0}: a statistics vertex shader drawn with no
    /// clipper plan writes no record through it.
    std::unique_ptr<::vitreo::graphics::BackendBuffer> m_stats_null_capture;
    /// The memory a null CBV's slot names: zeros nothing writes.
    [[nodiscard]] const ::vitreo::graphics::BackendBuffer* null_constants();
    std::once_flag m_null_constants_once;
    std::unique_ptr<::vitreo::graphics::BackendBuffer> m_null_constants;
    /// The word a heap window UAV without a counter resource binds in its
    /// auxiliary counter slot (Replayer::resolve_heap_window_slot).
    std::unique_ptr<::vitreo::graphics::BackendBuffer> m_window_counter_scratch;
    /// Geometry, hull and domain stages, lowered the way the D3D11 frontend
    /// lowers them. S_OK when the pipeline has none, or when each present
    /// stage compiled. E_INVALIDARG for a stage that is not that shader;
    /// E_NOTIMPL, with one UNIMPLEMENTED line, when the lowering cannot
    /// draw it.
    [[nodiscard]] u32 lower_shader_stages(const PipelineSource& src,
                                          PipelineState& pso, const char* api);
    /// The capture variant of the vertex shader (rasterization off), keyed
    /// by the bound vertex strides.
    /// @p relative keys records draw-relative behind a 16-byte header
    /// (DxbcTranslationOptions::capture_draw_relative), as the GPU resolve
    /// of an indirect draw lays them out.
    [[nodiscard]] ::vitreo::graphics::BackendPipeline* capture_variant(
        PipelineState& pso,
        const std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides,
        bool relative = false);
    /// The pass-through vertex shader plus the pipeline's pixel shader.
    /// `topology` is what the pass-through draw issues: Metal requires the
    /// pipeline to declare its input primitive class when the vertex
    /// function writes [[render_target_array_index]] or
    /// [[viewport_array_index]], as pass-through shaders do.
    [[nodiscard]] ::vitreo::graphics::BackendPipeline* passthrough_variant(
        PipelineState& pso, const SharedText& vertex_msl,
        std::unique_ptr<::vitreo::graphics::BackendPipeline>& slot,
        ::vitreo::graphics::BackendPrimitiveTopology topology,
        bool statistics = false);
    /// The pixel shader's MSL counting PSInvocations, or its own MSL when
    /// that translation failed (PipelineState::statistics_pixels false).
    [[nodiscard]] std::string statistics_fragment(PipelineState& pso);
    /// The 1x1 target a capture draw rasterizes into (nothing is kept).
    [[nodiscard]] ::vitreo::graphics::BackendTexture2D* capture_target();
    /// The software tessellator's two compute kernels.
    [[nodiscard]] bool tessellator_kernels(
        ::vitreo::graphics::BackendComputePipeline*& patch,
        ::vitreo::graphics::BackendComputePipeline*& scan);
    /// Bytes at a buffer GPU VA. CPU-visible memory is copied; a GPU-only
    /// buffer is read back when the backend can. False when it cannot.
    [[nodiscard]] bool read_buffer_va(u64 va, void* out, usize bytes);
    /// Bytes at a GPU VA in an UPLOAD heap, whose contents only the CPU
    /// writes: what the GPU will read, with no wait. False elsewhere.
    [[nodiscard]] bool read_upload_va(u64 va, void* out, usize bytes,
                                      bool committed_only = false);
    void root_signature_method(Marshaler& m, RootSignature& root, usize slot);
    void pipeline_state_method(Marshaler& m, PipelineState& pso, usize slot);
    /// SOSetTargets bindings for the list currently replaying. Each list
    /// starts with none; a bundle inherits the caller's. The filled-size
    /// word is a u32 at `filled_va` inside a buffer.
    struct SoTarget {
        bool bound{false};
        u64 data_va{0};
        u64 size{0};
        u64 filled_va{0};
    };
    std::array<SoTarget, D3D12_SO_BUFFER_SLOT_COUNT> m_so_targets{};
    std::unique_ptr<::vitreo::graphics::BackendComputePipeline> m_so_prepare;
    std::unique_ptr<::vitreo::graphics::BackendComputePipeline> m_so_repack;
    std::unique_ptr<::vitreo::graphics::BackendComputePipeline> m_so_compact;
    std::shared_ptr<::vitreo::graphics::BackendBuffer> m_so_stats;

    // -- command lists (d3d12_command_list.cpp) ------------------------------
    void create_command_allocator(Marshaler& m, Device& device);
    void create_command_list(Marshaler& m, Device& device, bool list1);
    /// ID3D12GraphicsCommandList4::BeginRenderPass (tier 0 recording).
    void begin_render_pass(Marshaler& m, CommandList& list, const char* name);
    void command_allocator_method(Marshaler& m, CommandAllocator& allocator,
                                  usize slot);
    void command_list_method(Marshaler& m, CommandList& list, usize slot);
    void record_error(CommandList& list, u32 error, const char* method,
                      const char* why);
    [[nodiscard]] bool snapshot_cpu_descriptor(GuestAddr handle,
                                               DescriptorType type,
                                               Descriptor& out);

private:
    // begin_render_pass's phases (d3d12_command_list.cpp).
    struct RenderPassPlannedTarget;
    struct RenderPassDepthPlan;
    [[nodiscard]] bool add_render_pass_resolves(
        std::vector<cmd::ResolveSubresource>& resolves, GuestAddr src_ptr,
        GuestAddr dst_ptr, u32 subresources, GuestAddr params, u32 format,
        u32 mode);
    [[gnu::always_inline]] [[nodiscard]] bool plan_render_pass_targets(
        CommandList& list, const char* name, u32 count, GuestAddr targets,
        std::vector<cmd::ResolveSubresource>& resolves,
        std::vector<RenderPassPlannedTarget>& planned,
        std::vector<cmd::RenderPassSurface>& surfaces);
    [[gnu::always_inline]] [[nodiscard]] bool plan_render_pass_depth(
        CommandList& list, const char* name, GuestAddr depth,
        cmd::SetRenderTargets& bind, RenderPassDepthPlan& plan,
        std::vector<cmd::RenderPassSurface>& surfaces);
    // command_list_method's per-method phases (d3d12_command_list.cpp).
    [[gnu::always_inline]] void command_list_close(Marshaler& m, CommandList& list, const char* name);
    void prepare_closed_compute_bindings(Recording& rec);
    [[gnu::always_inline]] void command_list_reset(Marshaler& m, CommandList& list);
    [[gnu::always_inline]] void record_clear_state(CommandListRecordState& st);
    [[gnu::always_inline]] void record_copy_buffer_region(CommandListRecordState& st);
    [[gnu::always_inline]] void record_copy_texture_region(CommandListRecordState& st);
    [[gnu::always_inline]] void record_copy_resource(CommandListRecordState& st);
    [[gnu::always_inline]] void record_resolve_subresource(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_viewports(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_scissor_rects(CommandListRecordState& st);
    [[gnu::always_inline]] void record_resource_barrier(CommandListRecordState& st);
    [[gnu::always_inline]] void record_execute_bundle(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_descriptor_heaps(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_root_signature(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_root_constants(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_root_view(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_index_buffer(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_vertex_buffers(CommandListRecordState& st);
    void record_so_set_targets(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_render_targets(CommandListRecordState& st);
    [[gnu::always_inline]] void record_clear_depth_stencil_view(CommandListRecordState& st);
    [[gnu::always_inline]] void record_clear_render_target_view(CommandListRecordState& st);
    [[gnu::always_inline]] void record_clear_unordered_access_view(CommandListRecordState& st);
    [[gnu::always_inline]] void record_discard_resource(CommandListRecordState& st);
    [[gnu::always_inline]] void record_event(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_predication(CommandListRecordState& st);
    [[gnu::always_inline]] void record_query(CommandListRecordState& st);
    [[gnu::always_inline]] void record_resolve_query_data(CommandListRecordState& st);
    [[gnu::always_inline]] void record_execute_indirect(CommandListRecordState& st);
    void record_copy_tiles(CommandListRecordState& st);
    void record_atomic_copy_buffer(CommandListRecordState& st);
    void record_resolve_subresource_region(CommandListRecordState& st);
    [[gnu::always_inline]] void record_write_buffer_immediate(CommandListRecordState& st);
    [[gnu::always_inline]] void record_end_render_pass(CommandListRecordState& st);
    [[gnu::always_inline]] void record_dispatch_rays(CommandListRecordState& st);
    [[gnu::always_inline]] void record_enhanced_barrier(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_blend_factor(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_pipeline_state(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_root_table(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_root_constant(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_pipeline_state1(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_shading_rate(CommandListRecordState& st);
    [[gnu::always_inline]] void record_set_front_and_back_stencil_ref(CommandListRecordState& st);

    // build_pipeline's and create_pipeline_state's phases (d3d12_pipeline.cpp).
    [[nodiscard]] u32 read_cached_pipeline_blob(const PipelineSource& src,
                                                std::vector<u8>& cached,
                                                const char* api);
    [[nodiscard]] u32 compile_graphics_pipeline_stages(
        const PipelineSource& src, PipelineState& pso, bool mesh,
        std::vector<u8>& first_bytes, std::vector<u8>& second_bytes,
        const char* api);
    [[nodiscard]] bool stream_subobject_extent(u32 type, u64 pointer,
                                               u64& inner_align, u64& inner_size);
    [[nodiscard]] bool read_stream_subobject(Marshaler& m, u32 type, GuestAddr at,
                                             PipelineSource& src, PipelineState& pso,
                                             GraphicsState& state, GuestAddr& elements,
                                             u32& element_count, const char* api);
    [[nodiscard]] bool parse_pipeline_stream(Marshaler& m, GuestAddr stream,
                                             GuestAddr stream_size, PipelineSource& src,
                                             PipelineState& pso, GraphicsState& state,
                                             GuestAddr& elements, u32& element_count,
                                             const char* api);
    // device_method's per-slot phases (d3d12_device.cpp).
    void device_get_custom_heap_properties(Marshaler& m);
    [[gnu::always_inline]] void device_make_resident_or_evict(Marshaler& m, bool evict);
    void device_get_resource_tiling(Marshaler& m);
    void device_get_adapter_luid(Marshaler& m);
    [[gnu::always_inline]] void device_set_residency_priority(Marshaler& m);
    [[gnu::always_inline]] void device_enqueue_make_resident(Marshaler& m);
    void device_create_protected_resource_session(Marshaler& m);
    void device_enumerate_meta_commands(Marshaler& m);
    void device_unknown_meta_command(Marshaler& m, usize slot);
    void device_root_signature_from_subobject_in_library(Marshaler& m);

public:

    // -- queues, fences and execution (d3d12_queue.cpp) ---------------------
    void create_command_queue(Marshaler& m, Device& device,
                              bool queue1 = false);
    /// Remove the device (GetDeviceRemovedReason then reports @p reason):
    /// creation fails with DXGI_ERROR_DEVICE_REMOVED and every fence reads
    /// UINT64_MAX (Learn, "Device removed"). The first reason sticks.
    void remove_device(u32 reason, const char* why, Device* which = nullptr);
    [[nodiscard]] bool device_removed() const;
    /// ID3D12Device1::SetEventOnMultipleFenceCompletion.
    void set_event_on_multiple_fences(Marshaler& m);
    /// One timeline and the value a blocking wait needs it to reach.
    using TimelineWait = std::pair<std::shared_ptr<FenceTimeline>, u64>;
    /// Block, with no timeout, until all (@p all) or any of @p waits are
    /// reached -- on whatever timeline each fence has by then -- or their
    /// device is removed. Called holding the frontend lock; gives up the
    /// thread's whole hold of it and of the DXGI API lock while it waits
    /// (FrontendWaitUnlock), so the caller re-finds its objects afterwards.
    /// False only when the calling thread is being terminated or a timeline
    /// cannot notify.
    [[nodiscard]] bool wait_timelines(const std::vector<TimelineWait>& waits,
                                      bool all, const char* profile_name);
    void create_fence(Marshaler& m, Device& device);
    void command_queue_method(Marshaler& m, CommandQueue& queue, usize slot);
    void queue_update_tile_mappings(Marshaler& m, CommandQueue& queue);
    void queue_copy_tile_mappings(Marshaler& m, CommandQueue& queue);
    /// Point @p resource's tiles at @p changes (later entries already won).
    /// References pool tiles first; on allocation failure the mappings are
    /// unchanged and the device is removed. Backend updates are ordered with
    /// this queue's pending work.
    void apply_tile_changes(CommandQueue& queue, Resource& resource,
                            const std::map<u32, TileAssignment>& changes);
    void fence_method(Marshaler& m, Fence& fence, usize slot);
    void pump_queue(CommandQueue& queue);
    void pump_all_queues();
    /// While one lives, what replay records is a queue's: in the shared
    /// stream, or beside it (CommandQueue::independent). Replay lock.
    class QueueWork {
    public:
        QueueWork(Frontend& frontend, const CommandQueue* queue);
        ~QueueWork();
        QueueWork(const QueueWork&) = delete;
        QueueWork& operator=(const QueueWork&) = delete;

    private:
        Frontend& m_frontend;
        bool m_outer;
        std::optional<::vitreo::graphics::GraphicsBackendDevice::QueueWorkScope> m_scope;
    };
    /// The QueueWork that lives is an independent queue's.
    bool m_independent_work{false};
    void execute(CommandQueue& queue,
                 const std::vector<std::shared_ptr<const Recording>>& lists);
    /// What an ExecuteCommandLists boundary orders: the lists after it come
    /// after the work submitted before them.
    void order_submission();
    /// The caller uses enhanced barriers, or renders to resources several
    /// queues may access at once: a submission waits for all earlier work.
    std::atomic<bool> m_submissions_order_all{false};
    /// The dispatches and copies recorded so far complete before later ones.
    void order_dispatches();
    /// Everything recorded from here on runs after everything before.
    void order_everything();
    [[nodiscard]] bool queue_signal(Fence& fence, u64 value);
    /// Set @p fence to @p value now, lower ones included (measured, a04
    /// "fence CPU Signal(3) (lower)": S_OK completed=3).
    [[nodiscard]] bool cpu_signal(Fence& fence, u64 value);
    /// A CPU Signal that raises the fence while no queue Wait on it is held,
    /// done without the replay lock (d3d12_queue.cpp); NeedsReplay leaves
    /// the fence untouched for the replay-locked cpu_signal + pump.
    enum class CpuSignalFast : u8 { Done, NeedsReplay };
    [[nodiscard]] CpuSignalFast cpu_signal_raise(Fence& fence, u64 value);
    /// ID3D12Fence::Signal and what signals as it does: cpu_signal() and the
    /// queue work it releases, in either lock mode. False: no memory.
    [[nodiscard]] bool signal_and_pump(Fence& fence, u64 value);
    /// Appends a queue Signal/Wait to @p queue's held work, counting a Wait
    /// in its fence's FenceTimeline::queued_waits first.
    void push_pending_fence_op(CommandQueue& queue, const CommandQueue::Pending& op);

    // -- replay (d3d12_replay.cpp) -------------------------------------------
    /// Translate one closed list's commands into backend work, in order,
    /// resolving root signatures and descriptor tables now.
    void replay_list(CommandQueue& queue, const Recording& recording,
                     u64* early_flush_ns = nullptr);
    // -- parallel replay (d3d12_replay_parallel.cpp) --------------------------
    /// Replay @p lists on worker threads at once, each captured into a
    /// backend list, then submit the lists in call order. False: nothing was
    /// submitted (a list cannot replay in parallel, or a worker met a CPU
    /// readback), and the caller replays the call serially.
    [[nodiscard]] bool execute_parallel(
        CommandQueue& queue, const std::vector<std::shared_ptr<const Recording>>& lists);
    /// Whether @p recording can replay on a worker: no command that waits
    /// for the GPU or keeps state across lists, no lowered pipeline. With a
    /// @p refusal (Close-time translation) a ResolveQueryData into a READBACK
    /// buffer can: it is applied at submission (CloseTranslation::query_ops).
    /// Counts the draws and dispatches into @p draws and those whose
    /// pipeline reads a heap window into @p windowed_draws (either null).
    [[nodiscard]] bool parallel_replay_eligible(const Recording& recording,
                                                usize* draws = nullptr,
                                                usize* windowed_draws = nullptr,
                                                const char** refusal = nullptr);
    /// At Close: queue @p recording for translation into a backend list
    /// (Recording::translated), which it gets when every command can be
    /// carried to execution as captured; otherwise replay keeps it.
    void close_translate(const std::shared_ptr<Recording>& recording);
    /// ExecuteCommandLists of @p lists with Close-time translation on: each
    /// translated list is submitted, every other one replayed, in order.
    void execute_translated(CommandQueue& queue,
                            const std::vector<std::shared_ptr<const Recording>>& lists,
                            u64* early_flush_ns);
    /// @p recording's translation (null: it stays with replay), made here
    /// when no thread has begun it. Begun by another thread: with @p wait its
    /// result once that thread is done, else null. The caller holds the
    /// frontend lock.
    CloseTranslation* finish_close_job(const std::shared_ptr<const Recording>& recording,
                                       bool wait);
    /// Wait for @p build's compile. No frontend lock needed or taken.
    void wait_for_build(DeferredPipelineBuild& build);
    /// Wait until no closed list is queued for the workers or on one.
    void drain_close_translations();
    /// The translation of @p recording, or null: it stays with replay.
    [[nodiscard]] std::shared_ptr<CloseTranslation> make_close_translation(
        const std::shared_ptr<const Recording>& recording);
    /// Sync the heap windows @p translation reads and submit its operations:
    /// by copy with @p keep, else moved. False: nothing was submitted.
    [[nodiscard]] bool submit_translated(CloseTranslation& translation, bool keep);
    /// Every view record @p translation bound from a copy (ReplayResources::
    /// RecordGroup) is still what its heap slot holds.
    [[nodiscard]] bool copied_records_current(CloseTranslation& translation);
    /// Submit one execution of the translated @p recording. False: replay it.
    [[nodiscard]] bool run_translated(const std::shared_ptr<const Recording>& recording);
    /// VITREO_D3D12_CLOSE_TRANSLATE, unless m_close_translate_off.
    [[nodiscard]] bool close_translating() const;
    /// Tests: replay every list at execute, whatever the switch says.
    bool m_close_translate_off{false};
    std::once_flag m_close_translate_once;
    std::once_flag m_close_workers_once;
    std::shared_ptr<struct CloseTranslateWorkers> m_close_workers;
    std::shared_ptr<struct CloseTranslatePool> m_close_translate_pool;
    /// Lists translated at Close, lists Close left to replay, and executions
    /// of a translated list that replayed instead; read by tests.
    std::atomic<u64> m_close_translated{0};
    std::atomic<u64> m_close_fallbacks{0};
    std::atomic<u64> m_close_stale{0};
    /// Replay @p recording on a parallel worker, with that worker's
    /// resources, for operations submitted into @p generation.
    void replay_list_parallel(struct ReplayResources& resources, u64 generation,
                              const Recording& recording);
    /// Replay @p recording into @p translation's captured list, with its
    /// resources (close_translate).
    void replay_list_close(CloseTranslation& translation, const Recording& recording);
    std::shared_ptr<struct ParallelReplay> m_parallel_replay;
    /// Lists replayed on parallel workers; read by tests.
    std::atomic<u64> m_parallel_replay_lists{0};
    /// Tests: share out every call of eligible lists, however small, and
    /// whatever its draws record (execute_parallel's cost gates).
    bool m_parallel_replay_force{false};
    /// Drop a render pass suspended during this ExecuteCommandLists and not
    /// resumed by the end of it (Learn: the pair is one ExecuteCommandLists).
    void end_execute_batch();
    /// CopyTiles recorded for a mapped reserved buffer or 2D texture.
    void replay_copy_tiles(const cmd::CopyTiles& command);
    /// Persistent backend objects the replay reuses across lists: descriptor
    /// tables, the root-constant upload ring, a zero buffer.
    std::shared_ptr<struct ReplayResources> m_replay;
    std::unique_ptr<::vitreo::graphics::BackendTexture2D> m_capture_target;
    std::unique_ptr<::vitreo::graphics::BackendComputePipeline> m_tess_patch;
    std::unique_ptr<::vitreo::graphics::BackendComputePipeline> m_tess_scan;

    // -- raytracing (d3d12_raytracing.cpp) -----------------------------------
    /// D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS at @p at. False
    /// with @p why for inputs the call must refuse; @p unimplemented set
    /// when they are valid but use a part Vitreo lacks (opacity micromaps).
    [[nodiscard]] bool read_rt_inputs(GuestAddr at, RtInputs& out,
                                      const char*& why, bool& unimplemented);
    /// The blob and scratch layout of @p inputs; false when the backend
    /// has no ray tracing or cannot size them.
    [[nodiscard]] bool rt_layout(const RtInputs& inputs, RtLayout& out);
    void prebuild_info(Marshaler& m);
    void check_driver_matching_identifier(Marshaler& m);
    /// The command-list DXR methods; false when @p slot is not one.
    [[nodiscard]] bool record_raytracing(Marshaler& m, CommandList& list,
                                         usize slot, const char* name);
    /// The structure whose blob starts at @p va, or null.
    [[nodiscard]] AccelerationStructure* acceleration_structure_at(u64 va);
    std::map<u64, AccelerationStructure> m_acceleration_structures;
    /// Bumped whenever the backend object a VA maps to changes (a heap
    /// window re-resolves its acceleration-structure slots then).
    u64 m_rt_generation{1};
    /// Every guest GPU-memory range, for a pass that dereferences VAs the
    /// app wrote (ARRAY_OF_POINTERS instance descriptions).
    [[nodiscard]] std::vector<::vitreo::graphics::BackendRtMemoryRange> rt_memory_ranges() const;

    // -- state objects (d3d12_state_object.cpp) -------------------------------
    /// CreateStateObject (@p grow 0) and AddToStateObject.
    void create_state_object(Marshaler& m, Device& device, bool add);
    // create_state_object's steps, in call order. Each returns false when it
    // has set the call's return value (the caller returns at once).
    [[nodiscard]] bool state_object_read_subobjects(StateObjectBuild& b);
    [[nodiscard]] bool state_object_read_subobject(StateObjectBuild& b, u32 k, u32 sub_type, GuestAddr d);
    [[nodiscard]] bool state_object_read_library(StateObjectBuild& b, GuestAddr d);
    [[nodiscard]] bool state_object_read_collection(StateObjectBuild& b, GuestAddr d);
    [[nodiscard]] bool state_object_resolve_association_targets(StateObjectBuild& b);
    [[nodiscard]] bool state_object_associate_exports(StateObjectBuild& b);
    [[nodiscard]] bool state_object_apply_configs(StateObjectBuild& b);
    [[nodiscard]] bool state_object_assign_identifiers(StateObjectBuild& b);
    [[nodiscard]] bool state_object_describe_program(StateObjectBuild& b);
    [[nodiscard]] bool state_object_build_kernel(StateObjectBuild& b, Device& device, GuestAddr iid, GuestAddr out);
    void state_object_properties_method(Marshaler& m, StateObject& so, usize slot);
    /// Identifier indices handed out so far (device-wide).
    u32 m_next_identifier{1};

    // Query heaps / command signatures (d3d12_device.cpp).
    void create_query_heap(Marshaler& m, Device& device);
    void create_command_signature(Marshaler& m, Device& device);
    void simple_child_method(Marshaler& m, Object& object, usize slot);

    /// Host threads running deferred backend compiles (DeferredPipelineBuild).
    /// Last member: ~Frontend stops it before any object it reads goes away.
    ///
    /// Two sorts of them: those a frame or a creation waits for (urgent), at
    /// the highest class and with every thread, and the rest ahead of time
    /// (background). The background never has all threads, and starts nothing
    /// while a frame waits.
    class BuildPool {
    public:
        explicit BuildPool(Frontend& frontend) : m_frontend(frontend) {}
        ~BuildPool() { stop(); }
        /// What is known of a pipeline when it is created.
        enum class Order : u8 {
            Rest,
            /// Created on its own while frames are presented: a frame draws
            /// with it soon.
            New,
            /// An earlier run of the program used it (DrawnPipelineList).
            Listed,
            /// finish_at_creation follows and still waits.
            Waited,
        };
        /// @p listed: an earlier run used the pipeline. @p shader: names its
        /// pixel (or only) shader; 0: none. @p waited_for: finish_at_creation
        /// follows.
        void submit(std::shared_ptr<DeferredPipelineBuild> build, PipelineState* pso,
                    bool listed, u64 shader, bool waited_for);
        /// A list has bound the pipeline: run @p build's compile before every
        /// other (it may stay queued elsewhere too: a worker skips one not
        /// Queued). False when the pool has stopped (nothing will run it).
        bool prioritize(std::shared_ptr<DeferredPipelineBuild> build, PipelineState* pso);
        /// A pipeline with @p shader is drawn: what is queued with the same
        /// one is likely to be next.
        void shader_used(u64 shader);
        /// Whether the creating thread, this one, should wait for the compile
        /// (finish_at_creation). Not the thread that presents: its frame would
        /// wait for one compile after the other, while the first list that
        /// binds them waits for all at once. Nor any while creations hold the
        /// frames up.
        [[nodiscard]] bool creation_waits();
        /// Waits, on the creating thread, for the compile of the pipeline it
        /// has just submitted, unless this burst of creations has already
        /// waited CREATION_WAIT_BUDGET in all: a precache then defers the rest.
        /// Stops when the next frame is overdue: its threads may be waiting
        /// for this one.
        void finish_at_creation(DeferredPipelineBuild& build);
        /// Waits, on the creating thread, while more than LISTED_AHEAD
        /// listed pipelines are still to be compiled, LISTED_WAIT_BUDGET in
        /// one burst at most: what the program will draw is compiled while
        /// it creates its pipelines, as on Windows, not at the first draws.
        void hold_back_creation();
        /// Whether the build of a pipeline created now keeps what it makes
        /// before a list has bound it: not in a precache, and no more than
        /// MAX_KEPT_UNUSED of them. Counted in PipelineState::kept_unused,
        /// which goes down when a list binds the pipeline or it is released.
        [[nodiscard]] bool keep_unused_pipeline();
        /// Destroys a pipeline whose last reference is gone. A compile that
        /// still reads it is not waited for: a worker destroys it afterwards.
        void retire(std::unique_ptr<Object> pipeline);
        /// Runs @p parts, of a compile that a frame waits for, on this thread
        /// and on every worker that is free, and returns when all are done.
        /// The caller holds no lock that a part takes, and none of the
        /// variant locks (Frontend::variant_mutex): it waits here for parts
        /// other threads have begun. A build is finished
        /// (ensure_backend_built) before a draw takes its variant lock.
        void run_parts(std::span<const std::function<void()>> parts);
        /// A frame waits for a compile that the calling thread runs itself:
        /// the background starts nothing until the scope ends.
        class FrameWaits {
        public:
            explicit FrameWaits(BuildPool& pool) : m_pool(pool) { m_pool.frame_waits(1); }
            ~FrameWaits() { m_pool.frame_waits(-1); }
            FrameWaits(const FrameWaits&) = delete;
            FrameWaits& operator=(const FrameWaits&) = delete;

        private:
            BuildPool& m_pool;
        };
        /// The calling thread presents a frame.
        void note_present() noexcept;
        [[nodiscard]] bool running() {
            std::lock_guard lock(m_mutex);
            return !m_stopping && !m_threads.empty();
        }
        void stop();
    private:
        friend struct BuildPoolTestAccess;
        using Clock = std::chrono::steady_clock;
        struct Item {
            std::shared_ptr<DeferredPipelineBuild> build;
            PipelineState* pso;
            /// A list has bound it: a frame waits for it.
            bool bound{false};
        };
        /// run_parts: the parts nobody has begun are taken one by one.
        struct Parts {
            std::span<const std::function<void()>> parts;
            std::atomic<usize> next{0};
            std::mutex mutex;
            diagnostics::wait_trace::Condition<std::condition_variable> done{
                diagnostics::wait_trace::Kind::D3d12Queue};
            usize left{0};
            static constexpr usize NONE = ~usize{0};
            /// Runs @p claimed, a part taken from next before the call, and
            /// then others until none is left to begin.
            void run(usize claimed = NONE);
        };
        /// What a worker has taken, and what it counts in until it is done.
        struct Work {
            Item item;
            std::shared_ptr<Parts> parts;
            /// The part of @c parts that is this worker's already.
            usize part{Parts::NONE};
            /// Not urgent.
            bool background{false};
            /// Background that nothing asks for (m_related, m_queue).
            bool backlog{false};
        };
        void worker();
        /// The caller holds m_mutex.
        void enqueue(Item item, Order order, u64 shader);
        /// What this burst of creations may still wait, under m_mutex.
        [[nodiscard]] Clock::duration creation_wait_left(Clock::time_point now);
        /// The next work by urgency, under m_mutex, counted as running: parts,
        /// bound by a list or waited for at creation; then listed, new,
        /// sharing a shader with a drawn one, the rest.
        /// Every source is asked once: parts are claimed by other threads
        /// without the lock.
        [[nodiscard]] bool take(Work& work, Clock::time_point now);
        /// Whether take() is worth a try. It may find nothing all the same.
        [[nodiscard]] bool has_work(Clock::time_point now);
        /// Where the next background compile comes from; null: none may
        /// start, or none is queued.
        [[nodiscard]] std::deque<Item>* background_queue(Clock::time_point now);
        /// Returns when has_work() or stop(), for a worker.
        void wait_for_work(std::unique_lock<std::mutex>& lock);
        /// The backlog compiles that may run side by side.
        [[nodiscard]] unsigned backlog_threads(Clock::time_point now) const;
        /// Whether a background compile may start.
        [[nodiscard]] bool background_may_start(Clock::time_point now) const;
        /// @p work is done, under m_mutex. Wakes the workers it held back.
        void finished(const Work& work);
        void frame_waits(int change);
        /// Frames are presented steadily and no precache is running, under
        /// m_mutex: the cores are the program's.
        [[nodiscard]] bool in_play(Clock::time_point now) const;
        /// Frames are presented, steadily (PLAY_AFTER) for a while.
        [[nodiscard]] bool presenting(Clock::time_point now) const;
        [[nodiscard]] static Clock::time_point at(const std::atomic<i64>& ns) {
            return Clock::time_point(std::chrono::duration_cast<Clock::duration>(
                std::chrono::nanoseconds(ns.load(std::memory_order_relaxed))));
        }
        /// Pipelines are being created in bulk, under m_mutex: the threads
        /// that create them come first.
        [[nodiscard]] bool in_precache(Clock::time_point now) const {
            return now - m_last_precache < PLAY_AFTER;
        }
        /// Sets m_play_threads by the cores that were idle since the last
        /// time, SPARE_WINDOW ago or longer. Under m_mutex, by a worker whose
        /// backlog compile is still counted.
        void measure_spare(Clock::time_point now);
        /// The same for @p idle cores with @p running backlog compiles among
        /// the busy ones.
        [[nodiscard]] static unsigned play_threads(unsigned before, double idle,
                                                   unsigned running, unsigned most);
        /// The next frame is overdue by what the last ones took.
        [[nodiscard]] bool frame_overdue(Clock::time_point now) const;
        void destroy_retired();
        void count_creation(Clock::time_point now);
        Frontend& m_frontend;
        std::mutex m_mutex;
        diagnostics::wait_trace::Condition<std::condition_variable> m_wake{
            diagnostics::wait_trace::Kind::D3d12Queue};
        diagnostics::wait_trace::Condition<std::condition_variable> m_listed_taken{
            diagnostics::wait_trace::Kind::D3d12Queue};
        std::deque<std::shared_ptr<Parts>> m_parts;
        std::deque<Item> m_urgent;
        std::deque<Item> m_listed;
        std::deque<Item> m_new;
        std::deque<Item> m_related;
        std::deque<Item> m_queue;
        /// Of m_queue, by shader; and the shaders drawn with so far.
        std::unordered_multimap<u64, Item> m_queued_by_shader;
        std::unordered_set<u64> m_used_shaders;
        /// Compiles running now: urgent ones, and those of them (and of
        /// threads outside the pool, FrameWaits) a frame waits for.
        unsigned m_urgent_running{0};
        unsigned m_frame_waits{0};
        unsigned m_background_running{0};
        unsigned m_backlog_running{0};
        /// Threads the background may have: the rest is there for a frame.
        /// And those of them the backlog has while the program is in play, or
        /// creates pipelines in bulk. Metal's compiler service takes a core
        /// for each compile; with all of them taken a creating thread of a
        /// low class gets a twentieth of one.
        unsigned m_background_threads{0};
        unsigned m_play_threads{MIN_PLAY_THREADS};
        unsigned m_precache_threads{MIN_PLAY_THREADS};
        ::vitreo::graphics::IdleCores m_idle_cores;
        Clock::time_point m_spare_measured{};
        std::vector<std::thread> m_threads;
        std::vector<std::unique_ptr<Object>> m_retired;
        /// Whether Metal still keeps what the backlog compiles. Asked by a
        /// worker, before each.
        bool (*m_spare_room)(){&::vitreo::platform::metal_cache_has_spare_room};
        bool m_stopping{false};
        static constexpr Clock::duration BURST_GAP{std::chrono::seconds(1)};
        static constexpr Clock::duration CREATION_WAIT_BUDGET{std::chrono::seconds(4)};
        static constexpr usize LISTED_AHEAD = 16;
        static constexpr Clock::duration LISTED_WAIT_BUDGET{std::chrono::seconds(60)};
        /// Threads the backlog always has in play, and the idle cores it
        /// leaves the program for its next peak.
        static constexpr unsigned MIN_PLAY_THREADS = 2;
        static constexpr double IDLE_CORES_LEFT = 1.5;
        static constexpr Clock::duration SPARE_WINDOW{std::chrono::milliseconds(250)};
        /// A worker looks this often whether what is queued may start by now.
        static constexpr Clock::duration LOOK_AGAIN{std::chrono::milliseconds(200)};
        /// Creations in one second that make it a precache.
        static constexpr u32 PRECACHE_RATE = 20;
        static constexpr u32 MAX_KEPT_UNUSED = 256;
        /// Pipelines waiting in m_new. More are a precache behind a moving
        /// picture, not what the next frames draw.
        static constexpr usize MAX_NEW = 256;
        /// Play begins with frames no further apart than the first, for as
        /// long as the second, and ends without one for as long as the third:
        /// a frame that waited for compiles does not end it.
        static constexpr Clock::duration PLAY_FRAME_GAP{std::chrono::milliseconds(500)};
        static constexpr Clock::duration PLAY_AFTER{std::chrono::seconds(3)};
        static constexpr Clock::duration PLAY_ENDS{std::chrono::seconds(3)};
        /// A frame is overdue after twice the last one's time, within these.
        static constexpr Clock::duration OVERDUE_MIN{std::chrono::milliseconds(80)};
        static constexpr Clock::duration OVERDUE_MAX{std::chrono::milliseconds(500)};
        /// How long no creation waits after one that held a frame up.
        static constexpr Clock::duration NO_CREATION_WAIT{std::chrono::seconds(10)};
        /// A thread that presented this recently is the one that presents.
        static constexpr Clock::duration PRESENTS_FROM{std::chrono::seconds(10)};
        Clock::time_point m_last_creation{};
        Clock::duration m_creation_waited{};
        Clock::time_point m_no_creation_wait_until{};
        /// Ends LISTED_WAIT_BUDGET, set by a burst's first held creation.
        Clock::time_point m_listed_wait_end{};
        Clock::time_point m_rate_start{};
        u32 m_rate_count{0};
        Clock::time_point m_last_precache{};
        std::atomic<i64> m_last_present_ns{0};
        std::atomic<i64> m_last_gap_ns{0};
        std::atomic<i64> m_steady_since_ns{0};
        /// When the calling thread last presented.
        static inline thread_local Clock::time_point t_presented{};
    };
    /// What earlier runs drew with. Tests set their own.
    DrawnPipelineList* m_drawn_pipelines{&DrawnPipelineList::instance()};
    BuildPool m_build_pool{*this};
};

/// Takes the frontend lock (d3d12_lock.hpp) in @p mode, exclusive unless
/// told otherwise, and profiles the wait (VITREO_D3D12_PROFILE).
class FrontendLock {
public:
    explicit FrontendLock(Frontend& frontend,
                          FrontendRwLock::Mode mode = FrontendRwLock::Mode::Exclusive)
        : m_frontend(frontend) {
        if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            const u64 start = ::vitreo::graphics::frame_profile::now_ns();
            if (m_frontend.m_lock.lock(mode)) {
                ::vitreo::graphics::frame_profile::add(
                    ::vitreo::graphics::frame_profile::Time::LockWait,
                    ::vitreo::graphics::frame_profile::now_ns() - start);
                ::vitreo::graphics::frame_profile::add(
                    ::vitreo::graphics::frame_profile::Counter::LockContended);
            }
        } else {
            (void)m_frontend.m_lock.lock(mode);
        }
        if (m_frontend.m_has_staged_objects.load(std::memory_order_acquire) &&
            m_frontend.m_lock.mode() == FrontendRwLock::Mode::Exclusive) {
            m_frontend.merge_staged_objects();
        }
    }
    ~FrontendLock() {
        m_frontend.m_lock.unlock();
        if (!t_deferred_guest_calls.empty() && m_frontend.m_lock.depth() == 0) {
            m_frontend.run_deferred_guest_calls();
        }
    }
    FrontendLock(const FrontendLock&) = delete;
    FrontendLock& operator=(const FrontendLock&) = delete;

private:
    Frontend& m_frontend;
};

/// Releases the frontend lock for its scope -- only when the calling thread
/// (which must hold it) holds it exactly once, in either mode. Held more
/// deeply (a guest callback made under the lock re-entered the frontend),
/// the outer frame still uses the objects it looked up, so the lock stays
/// held and released() is false. Everything the scope touches must be the
/// caller's own or separately synchronized. The hold is retaken in the mode
/// it had.
class FrontendUnlock {
public:
    explicit FrontendUnlock(Frontend& frontend) : m_frontend(frontend) {
        m_mode = m_frontend.m_lock.release_if_outermost();
    }
    ~FrontendUnlock() {
        if (m_mode == FrontendRwLock::Mode::None) return;
        if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            const u64 start = ::vitreo::graphics::frame_profile::now_ns();
            if (m_frontend.m_lock.reacquire(m_mode)) {
                ::vitreo::graphics::frame_profile::add(
                    ::vitreo::graphics::frame_profile::Time::LockWait,
                    ::vitreo::graphics::frame_profile::now_ns() - start);
                ::vitreo::graphics::frame_profile::add(
                    ::vitreo::graphics::frame_profile::Counter::LockContended);
            }
        } else {
            (void)m_frontend.m_lock.reacquire(m_mode);
        }
        if (m_mode == FrontendRwLock::Mode::Exclusive) m_frontend.merge_staged_objects();
    }
    [[nodiscard]] bool released() const noexcept {
        return m_mode != FrontendRwLock::Mode::None;
    }
    FrontendUnlock(const FrontendUnlock&) = delete;
    FrontendUnlock& operator=(const FrontendUnlock&) = delete;

private:
    Frontend& m_frontend;
    FrontendRwLock::Mode m_mode{FrontendRwLock::Mode::None};
};

/// A guest structure, or a few in a row, copied at once: its fields come from
/// the copy, not each from a guest access of its own. The read_* take the
/// guest addresses the Frontend's do and answer as those (zero for what is not
/// readable): what the copy does not hold is read by them.
template <usize kBytes>
class GuestFields {
public:
    static constexpr usize kCapacity = kBytes;
    explicit GuestFields(const Frontend& frontend) : m_frontend(frontend) {}
    GuestFields(const Frontend& frontend, GuestAddr at, usize size) : m_frontend(frontend) {
        load(at, size);
    }
    /// Take @p size bytes from @p at instead of what is held.
    void load(GuestAddr at, usize size) {
        m_at = at;
        m_size = size != 0 && size <= kBytes &&
                         m_frontend.m_memory.read_bytes(at, m_bytes, size).is_ok()
                     ? size
                     : 0;
    }
    [[nodiscard]] u32 read_u32(GuestAddr address) const {
        u32 value;
        return held(address, value) ? value : m_frontend.read_u32(address);
    }
    [[nodiscard]] u64 read_u64(GuestAddr address) const {
        u64 value;
        return held(address, value) ? value : m_frontend.read_u64(address);
    }
    [[nodiscard]] float read_f32(GuestAddr address) const {
        return std::bit_cast<float>(read_u32(address));
    }
    [[nodiscard]] GuestAddr read_pointer(GuestAddr address) const {
        return m_frontend.m_is_64bit ? read_u64(address) : read_u32(address);
    }

private:
    template <typename T>
    [[nodiscard]] bool held(GuestAddr address, T& value) const {
        const GuestAddr offset = address - m_at;
        if (offset > m_size || m_size - offset < sizeof(T)) return false;
        std::memcpy(&value, m_bytes + offset, sizeof(T));
        return true;
    }
    const Frontend& m_frontend;
    GuestAddr m_at{0};
    usize m_size{0};
    Byte m_bytes[kBytes];
};

/// Gives up the calling thread's whole frontend hold, at any depth, for a
/// blocking fence wait, and takes it back at that depth. On Windows a fence
/// wait holds nothing the Signal that ends it needs, so the wait may not
/// keep the lock even when a guest callback made under it re-entered the
/// frontend. A frame below the wait sees the frontend as other threads left
/// it: it re-finds every object it uses afterwards.
class FrontendWaitUnlock {
public:
    explicit FrontendWaitUnlock(Frontend& frontend)
        : m_frontend(frontend), m_held(frontend.m_lock.suspend()) {}
    ~FrontendWaitUnlock() {
        if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            const u64 start = ::vitreo::graphics::frame_profile::now_ns();
            if (m_frontend.m_lock.resume(m_held)) {
                ::vitreo::graphics::frame_profile::add(
                    ::vitreo::graphics::frame_profile::Time::LockWait,
                    ::vitreo::graphics::frame_profile::now_ns() - start);
                ::vitreo::graphics::frame_profile::add(
                    ::vitreo::graphics::frame_profile::Counter::LockContended);
            }
        } else {
            (void)m_frontend.m_lock.resume(m_held);
        }
        if (m_held.mode == FrontendRwLock::Mode::Exclusive) m_frontend.merge_staged_objects();
    }
    FrontendWaitUnlock(const FrontendWaitUnlock&) = delete;
    FrontendWaitUnlock& operator=(const FrontendWaitUnlock&) = delete;

private:
    Frontend& m_frontend;
    FrontendRwLock::Suspended m_held;
};

/// m_replay_mutex for a whole ExecuteCommandLists, its wait profiled as a
/// lock wait.
class ReplayLock {
public:
    explicit ReplayLock(Frontend& frontend) : m_lock(frontend.m_replay_mutex, std::defer_lock) {
        if (m_lock.try_lock()) return;
        const bool profile = ::vitreo::graphics::frame_profile::enabled();
        const u64 start = profile ? ::vitreo::graphics::frame_profile::now_ns() : 0;
        m_lock.lock();
        if (profile) {
            ::vitreo::graphics::frame_profile::add(::vitreo::graphics::frame_profile::Time::LockWait,
                                         ::vitreo::graphics::frame_profile::now_ns() - start);
            ::vitreo::graphics::frame_profile::add(::vitreo::graphics::frame_profile::Counter::LockContended);
        }
    }

private:
    std::unique_lock<std::mutex> m_lock;
};

/// The D3D12_COMPATIBILITY_SHARED_FLAGS rules of ID3D12CompatibilityDevice::
/// CreateSharedHeap / CreateSharedResource (d3d12_config.cpp): S_OK, or the
/// failure (a loud one for the flags Vitreo has no interop for).
[[nodiscard]] u32 compatibility_flags_error(u32 flags, u32 heap_flags,
                                            const char* api);

/// A DXGI *_TYPELESS format (its textures are viewed as typed members).
[[nodiscard]] bool texture_is_typeless(u32 dxgi_format);

/// The backend texture of @p desc is made for views that reinterpret its
/// format (BackendTexture2DDesc::pixel_format_view, which costs Metal its
/// lossless compression): a typeless resource or castable formats. Not a
/// typeless depth-stencil resource with one plane (R16 / R32_TYPELESS):
/// its SRVs read the depth plane in the storage format
/// (Replayer::bind_view), and its DSVs are that format. Nor a 2D
/// B8G8R8A8 / B8G8R8X8_TYPELESS one without UAVs: its views are the
/// storage format or its sRGB twin. Creation and the
/// placement size query (texture_placement) both use this.
[[nodiscard]] bool texture_needs_format_views(const ResourceDescription& desc);

/// The DXGI_FORMAT -> backend storage format of a texture resource.
[[nodiscard]] ::vitreo::graphics::PixelFormat texture_format_for(u32 dxgi_format,
                                                       u32 resource_flags);

/// Bytes per element of a DXGI format for buffer views and copies; 0 when the
/// format has none (block compressed formats report their block size through
/// format_block_info).
[[nodiscard]] u32 dxgi_element_bytes(u32 dxgi_format);
/// Words 1-7 of a raw typed buffer entry (graphics::kTypedBufferRaw) for a
/// view of @p dxgi_format whose element 0 is at @p device_address, with an
/// SRV's @p component_mapping (D3D12 encoding): false for a format the raw
/// path has no layout for (d3d12_typed_raw.cpp).
[[nodiscard]] bool typed_raw_layout(u32 dxgi_format, u64 device_address,
                                    u32 num_elements, u32 component_mapping,
                                    std::array<u32, 7>& words,
                                    u32 known_element_bytes = 0);
/// The element bytes of a typed buffer view of @p dxgi_format the raw path
/// can read, 0 when it has no layout for the format.
[[nodiscard]] u32 typed_raw_element_bytes(u32 dxgi_format);

/// Block extent and bytes of @p dxgi_format (1x1 for uncompressed).
struct FormatBlock {
    u32 width{1};
    u32 height{1};
    u32 bytes{0};
};
[[nodiscard]] FormatBlock format_block_info(u32 dxgi_format);

}  // namespace vitreo::winapi::d3d12
