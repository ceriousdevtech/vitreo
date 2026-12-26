// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_deferred.cpp
/// @brief Deferred contexts and command lists: the ID3D11DeviceContext that
///        records instead of executing, FinishCommandList and
///        ExecuteCommandList.
///
/// Sources: Learn (ID3D11Device::CreateDeferredContext,
/// ID3D11DeviceContext::FinishCommandList / ExecuteCommandList / Map /
/// UpdateSubresource / GetData / GetType, ID3D11DeviceContext4::Signal) and the
/// Windows measurements in tools/oracle_probe/d3d11_a12_object_model_probe
/// (section [def]) and d3d11_deferred_rules_probe (.expected beside each).
///
/// Design. Vitreo reports DriverCommandLists = FALSE (D3D11_FEATURE_THREADING),
/// the same answer WARP gives, and implements command lists the way the
/// Windows runtime does for such a driver: a deferred context RECORDS each
/// call -- slot number, argument values, a copy of everything its pointer
/// arguments point at, and a reference on every object it names -- and
/// ExecuteCommandList replays those calls on the executing context through
/// the ordinary method dispatch (impl_ContextMethod). Nothing recorded runs
/// before the list executes: not a draw, not a Clear, UpdateSubresource,
/// Copy*, query Begin/End or a Map upload. Replaying at execute time also
/// resolves every resource then, so a list sees the storage its resources
/// have when it runs, and predication, occlusion counting and stream output
/// behave exactly as on the immediate context.
///
/// State (Learn, ExecuteCommandList / FinishCommandList): a list never
/// inherits the executing context's state. It starts from the state its
/// deferred context had when recording began -- the default, or what a
/// FinishCommandList(TRUE) preserved -- and afterwards the executing context
/// gets its own state back (RestoreContextState TRUE) or the default (FALSE).
/// The deferred context's own state is updated at record time too, so its
/// Get* methods answer what was set.

#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/d3d11/d3d11_switches.hpp"
#include "winapi/graphics/d3d11/d3d11_capture.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/format_converter.hpp"
#include "winapi/graphics/d3d11/d3d11_state_census.hpp"

#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline d3d11 {

namespace {

/// winerror.h D3D11_ERROR_DEFERRED_CONTEXT_MAP_WITHOUT_INITIAL_DISCARD: the
/// first Map of a resource after CreateDeferredContext or FinishCommandList
/// was not WRITE_DISCARD (measured on buffers, and for every NO_OVERWRITE
/// of a texture).
constexpr u32 kMapWithoutInitialDiscard = 0x887C0004u;
/// OMSetRenderTargetsAndUnorderedAccessViews: NumRTVs /
/// NumUAVs = D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL /
/// D3D11_KEEP_UNORDERED_ACCESS_VIEWS leave those bindings alone.
constexpr u32 kKeepBindings = 0xFFFFFFFFu;
/// No D3D11 register space is wider (128 t# slots); a larger count is refused
/// by the method before it reads the array, so there is nothing to copy.
constexpr u32 kMaxRecordedArray = 128;
constexpr usize kArenaChunkBytes = 64 * 1024;
constexpr usize kPooledArenaChunks = 64;
/// Synthetic call frame: the arguments (x64 home area + stack slots, x86
/// stack slots) below kReplayMappedOffset, the D3D11_MAPPED_SUBRESOURCE a
/// replayed Map writes above it.
constexpr usize kReplayFrameBytes = 256;
constexpr usize kReplayMappedOffset = 0x80;

// Contiguous indexed-indirect runs can be candidates for keeping frontend
// draw state. The tail's replay wall time is an upper bound on removable
// work, including any PSO compilation or lock-release windows.
struct DeferredRunProfile {
    using Clock = std::chrono::steady_clock;
    Clock::time_point window_start{};
    u64 lists{0};
    u64 slot39_runs{0};
    u64 slot39_calls{0};
    u64 candidate_runs{0};
    u64 candidate_tail_calls{0};
    Clock::duration candidate_tail_wall{};

    void finish_list() {
        ++lists;
        const auto now = Clock::now();
        if (window_start == Clock::time_point{}) window_start = now;
        if (now - window_start < std::chrono::seconds(1)) return;
        const auto ms = [](Clock::duration time) {
            return std::chrono::duration<double, std::milli>(time).count();
        };
        if (slot39_calls != 0) {
            std::fprintf(stderr,
                         "[d3d11-deferred-run] t_ms=%.3f tid=%u window_ms=%.3f "
                         "lists=%llu slot39_runs=%llu slot39_calls=%llu "
                         "candidate_runs=%llu candidate_tail_calls=%llu "
                         "candidate_tail_wall_ms_upper=%.3f\n",
                         ms(now.time_since_epoch()), g_vitreo_trace_tid,
                         ms(now - window_start),
                         static_cast<unsigned long long>(lists),
                         static_cast<unsigned long long>(slot39_runs),
                         static_cast<unsigned long long>(slot39_calls),
                         static_cast<unsigned long long>(candidate_runs),
                         static_cast<unsigned long long>(candidate_tail_calls),
                         ms(candidate_tail_wall));
        }
        *this = {};
        window_start = now;
    }
};


/// The translation census (VITREO_D3D11_DEFERRED_TRANSLATE_CENSUS=1,
/// DIAGNOSTIC): recorded draws translated and replayed, by the reason a draw
/// was not translated, and lists executed by splicing or replayed, by the
/// reason they were not spliced. Counted only while enabled; one
/// [d3d11-deferred-translate] line a second.
class TranslateCensus {
public:
    static TranslateCensus& instance() {
        static TranslateCensus* census = new TranslateCensus();
        return *census;
    }
    [[nodiscard]] bool enabled() const noexcept { return m_enabled; }
    void translated() { bump(m_translated); }
    void rejected(const char* why) { note(m_rejections, why); }
    void spliced(u64 runs_translated, u64 runs_replayed) {
        if (!m_enabled) return;
        std::lock_guard<std::mutex> lock(m_mu);
        ++m_lists_spliced;
        m_runs_translated += runs_translated;
        m_runs_replayed += runs_replayed;
        print_locked();
    }
    void replayed(const char* why) { note(m_fallbacks, why); }

private:
    TranslateCensus() {
        m_enabled = switches::d3d11::d3d11_deferred_translate_census.read_now();
    }
    void bump(u64& counter) {
        if (!m_enabled) return;
        std::lock_guard<std::mutex> lock(m_mu);
        ++counter;
        print_locked();
    }
    void note(std::map<std::string, u64>& reasons, const char* why) {
        if (!m_enabled) return;
        std::lock_guard<std::mutex> lock(m_mu);
        ++reasons[why != nullptr ? why : "?"];
        print_locked();
    }
    void print_locked() {
        const auto now = std::chrono::steady_clock::now();
        if (m_window == std::chrono::steady_clock::time_point{}) m_window = now;
        if (now - m_window < std::chrono::seconds(1)) return;
        u64 rejected = 0;
        for (const auto& [why, count] : m_rejections) rejected += count;
        u64 fallbacks = 0;
        for (const auto& [why, count] : m_fallbacks) fallbacks += count;
        std::fprintf(stderr,
                     "[d3d11-deferred-translate] draws_translated=%llu "
                     "draws_replayed=%llu lists_spliced=%llu "
                     "lists_replayed=%llu runs_translated=%llu "
                     "runs_replayed=%llu\n",
                     static_cast<unsigned long long>(m_translated),
                     static_cast<unsigned long long>(rejected),
                     static_cast<unsigned long long>(m_lists_spliced),
                     static_cast<unsigned long long>(fallbacks),
                     static_cast<unsigned long long>(m_runs_translated),
                     static_cast<unsigned long long>(m_runs_replayed));
        for (const auto& [why, count] : m_rejections) {
            std::fprintf(stderr,
                         "[d3d11-deferred-translate]   draw replayed: %s %llu\n",
                         why.c_str(), static_cast<unsigned long long>(count));
        }
        for (const auto& [why, count] : m_fallbacks) {
            std::fprintf(stderr,
                         "[d3d11-deferred-translate]   list replayed: %s %llu\n",
                         why.c_str(), static_cast<unsigned long long>(count));
        }
        m_rejections.clear();
        m_fallbacks.clear();
        m_translated = m_lists_spliced = m_runs_translated = m_runs_replayed =
            0;
        m_window = now;
    }

    bool m_enabled{false};
    std::mutex m_mu;
    std::chrono::steady_clock::time_point m_window{};
    u64 m_translated{0};
    u64 m_lists_spliced{0};
    u64 m_runs_translated{0};
    u64 m_runs_replayed{0};
    std::map<std::string, u64> m_rejections;
    std::map<std::string, u64> m_fallbacks;
};

/// The draws a deferred context can translate when it records them:
/// DrawIndexed, Draw, DrawIndexedInstanced, DrawInstanced and the two
/// indirect draws. DrawAuto reads a stream-output count.
[[nodiscard]] constexpr bool translatable_draw_slot(usize slot) {
    return slot == 12 || slot == 13 || slot == 20 || slot == 21 ||
           slot == 39 || slot == 40;
}

/// Recorded commands whose replay reads none of the executing context's
/// bindings, only their own arguments: the copies, UpdateSubresource, the
/// clears, GenerateMips, ResolveSubresource and the Discard* calls.
[[nodiscard]] constexpr bool binding_independent_slot(usize slot) {
    switch (slot) {
    case 46: case 47: case 48: case 49: case 50: case 51: case 52: case 53:
    case 54: case 57: case 115: case 116: case 117: case 118: case 132:
    case 133:
        return true;
    default:
        return false;
    }
}

/// State setters whose replay does more than bind: OMSetRenderTargetsAnd-
/// UnorderedAccessViews and CSSetUnorderedAccessViews set UAV counters,
/// SOSetTargets a buffer's filled size. They are replayed wherever they
/// are, with the bindings of that point.
[[nodiscard]] constexpr bool setter_with_effects(usize slot) {
    return slot == 34 || slot == 37 || slot == 68;
}
}  // namespace

// -----------------------------------------------------------------------------
// Object model
// -----------------------------------------------------------------------------

GuestAddr D3D11Manager::deferred_context_of(GuestAddr interface_address) const {
    if (m_deferred_contexts.contains(interface_address)) {
        return interface_address;
    }
    const auto facet = m_deferred_annotations.find(interface_address);
    return facet != m_deferred_annotations.end() ? facet->second : 0;
}

void D3D11Manager::create_deferred_context(Marshaler& m, GuestAddr self) {
    // CreateDeferredContext(ContextFlags, ppDeferredContext); the 1/2/3
    // versions take the same arguments and return the same object.
    const u32 context_flags = m.arg32(1);
    const GuestAddr context_out = m.arg_ptr(2);
    Device* device = find_device(self);
    if (device == nullptr) {
        m.set_return(d3d11::E_INVALIDARG);
        return;
    }
    // Learn: ContextFlags is reserved and must be 0. Measured: E_INVALIDARG
    // with *ppDeferredContext untouched.
    if (context_flags != 0) {
        d3d11_diag("ID3D11Device::CreateDeferredContext flags=0x%x -> "
                   "E_INVALIDARG (reserved, must be 0)", context_flags);
        m.set_return(d3d11::E_INVALIDARG);
        return;
    }
    // Learn (CreateDeferredContext): "returns DXGI_ERROR_INVALID_CALL if the
    // device was created with the D3D11_CREATE_DEVICE_SINGLETHREADED value".
    // Measured: the out-parameter is left untouched.
    if ((device->creation_flags & d3d11::CREATE_DEVICE_SINGLETHREADED) != 0) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    if (context_out == 0) {
        // Learn: a NULL ppDeferredContext validates the arguments only.
        m.set_return(0x00000001u);  // S_FALSE
        return;
    }
    const GuestAddr owner = m_interfaces.find(self)->second.owner;
    const GuestAddr address = allocate_object(m_context_vtable);
    const GuestAddr annotation =
        address != 0 ? allocate_object(m_annotation_vtable) : 0;
    if (address == 0 || annotation == 0) {
        if (address != 0) free_object(address);
        m.set_return(d3d11::E_OUTOFMEMORY);
        return;
    }
    m_interfaces.emplace(address, Interface{owner, InterfaceType::Context});
    m_interfaces.emplace(annotation,
                         Interface{owner, InterfaceType::Annotation});
    m_context_states.emplace(address, ContextState{});
    DeferredContext context{};
    context.device_owner = owner;
    context.annotation_interface = annotation;
    context.context_flags = context_flags;
    context.recording = new_recording();
    context.lane = graphics_locks::acquire_pooled_lane();
    m_deferred_contexts.emplace(address, std::move(context));
    m_deferred_annotations.emplace(annotation, address);
    // A device child holds its device (measured: device-refs+1).
    (void)add_ref(device->device_interface);
    if (m.write_ptr(context_out, address).is_err()) {
        (void)deferred_release(address);
        m.set_return(d3d11::E_POINTER);
        return;
    }
    d3d11_diag("ID3D11Device::CreateDeferredContext -> 0x%llx",
               static_cast<unsigned long long>(address));
    m.set_return(d3d11::S_OK);
}

u32 D3D11Manager::deferred_add_ref(GuestAddr context) {
    auto found = m_deferred_contexts.find_live(context);
    if (found == nullptr) return 0;
    return found->ref_count.retain();
}

u32 D3D11Manager::deferred_release(GuestAddr context) {
    auto found = m_deferred_contexts.find_live(context);
    if (found == nullptr) return 0;
    const std::optional<u32> released =
        found->ref_count.release_if_held();
    if (!released) return 0;
    if (*released > 0) return *released;
    // The last reference: the recording, the bindings and both facets go,
    // then the device reference -- last, because it can destroy the device.
    DeferredContext dead = std::move((*found));
    retire_scratch(dead.scratch);
    m_deferred_contexts.erase(m_deferred_contexts.key_of(*found));
    m_deferred_annotations.erase(dead.annotation_interface);
    if (dead.recording) release_recording(*dead.recording);
    clear_context_state(context);
    m_context_states.erase(context);
    m_interfaces.erase(context);
    m_interfaces.erase(dead.annotation_interface);
    free_object(context);
    free_object(dead.annotation_interface);
    graphics_locks::recycle_pooled_lane(dead.lane);
    const auto device = m_devices.find(dead.device_owner);
    if (device != m_devices.end()) {
        (void)release(device->second.device_interface);
    }
    return 0;
}

u32 D3D11Manager::deferred_query_interface(Marshaler& m, GuestAddr context) {
    // Measured (a12 [qi] deferred_context): IUnknown, ID3D11DeviceChild,
    // ID3D11DeviceContext..4 are the deferred context itself -- never the
    // immediate one -- and ID3DUserDefinedAnnotation is its own facet. It
    // answers nothing else: not ID3D11Multithread, not ID3D11VideoContext.
    const GuestAddr object_out = m.arg_ptr(2);
    if (object_out == 0) return d3d11::E_POINTER;
    (void)m.write_ptr(object_out, 0);
    auto found = m_deferred_contexts.find_live(context);
    GuidBytes iid{};
    if (found == nullptr || !read_guid(m.arg_ptr(1), iid)) {
        return d3d11::E_NOINTERFACE;
    }
    GuestAddr result = 0;
    if (guid_equal(iid, IID_IUNKNOWN) ||
        guid_equal(iid, IID_ID3D11DEVICECHILD) ||
        guid_equal(iid, IID_ID3D11DEVICECONTEXT) ||
        guid_equal(iid, IID_ID3D11DEVICECONTEXT1) ||
        guid_equal(iid, IID_ID3D11DEVICECONTEXT2) ||
        guid_equal(iid, IID_ID3D11DEVICECONTEXT3) ||
        guid_equal(iid, IID_ID3D11DEVICECONTEXT4)) {
        result = context;
    } else if (guid_equal(iid, IID_ID3DUSERDEFINEDANNOTATION)) {
        result = found->annotation_interface;
    }
    if (result == 0) return d3d11::E_NOINTERFACE;
    (void)found->ref_count.retain();
    if (m.write_ptr(object_out, result).is_err()) {
        (void)found->ref_count.release();
        return d3d11::E_POINTER;
    }
    return d3d11::S_OK;
}

// -----------------------------------------------------------------------------
// References a recording holds
// -----------------------------------------------------------------------------

// hold_object / unhold_object: d3d11_child_refcount.cpp (reference counts).

template <typename F>
void D3D11Manager::visit_bound_objects(const ContextBindings& b, F&& f) {
    // Exactly the objects clear_context_state releases: a snapshot applied
    // to a live context is released by it.
    const auto each = [&](const auto& slots) {
        for (const GuestAddr address : slots) {
            if (address != 0) f(address);
        }
    };
    const auto one = [&](GuestAddr address) {
        if (address != 0) f(address);
    };
    // A stage bound with class instances holds the application's shader and
    // the instances (ContextBindings::linked), not its specialisation.
    const auto shader = [&](GuestAddr bound, LinkedStage stage) {
        const auto& linked = b.linked[static_cast<usize>(stage)];
        if (linked.shader == 0) {
            one(bound);
            return;
        }
        one(linked.shader);
        each(linked.instances);
    };
    shader(b.vertex_shader, LinkedStage::Vertex);
    shader(b.pixel_shader, LinkedStage::Pixel);
    shader(b.compute_shader, LinkedStage::Compute);
    shader(b.geometry_shader, LinkedStage::Geometry);
    shader(b.hull_shader, LinkedStage::Hull);
    shader(b.domain_shader, LinkedStage::Domain);
    each(b.vertex_constant_buffers);
    each(b.pixel_constant_buffers);
    each(b.compute_constant_buffers);
    each(b.geometry_constant_buffers);
    each(b.hull_constant_buffers);
    each(b.domain_constant_buffers);
    each(b.vertex_shader_resources);
    each(b.pixel_shader_resources);
    each(b.compute_shader_resources);
    each(b.geometry_shader_resources);
    each(b.hull_shader_resources);
    each(b.domain_shader_resources);
    each(b.vertex_samplers);
    each(b.pixel_samplers);
    each(b.compute_samplers);
    each(b.geometry_samplers);
    each(b.hull_samplers);
    each(b.domain_samplers);
    each(b.compute_unordered_access_views);
    each(b.output_merger_unordered_access_views);
    each(b.stream_out_targets);
    one(b.input_layout);
    one(b.blend_state);
    one(b.rasterizer_state);
    one(b.depth_stencil_state);
    each(b.vertex_buffers);
    one(b.index_buffer);
    each(b.render_targets);
    one(b.depth_stencil_view);
    one(b.predicate);
}

void D3D11Manager::hold_bindings(const ContextBindings& b) {
    visit_bound_objects(b, [this](GuestAddr address) {
        (void)hold_object(address);
    });
}

void D3D11Manager::unhold_bindings(const ContextBindings& b) {
    visit_bound_objects(b, [this](GuestAddr address) {
        unhold_object(address);
    });
}

void D3D11Manager::retain_bound_objects(const ContextBindings& b) {
    visit_bound_objects(b, [this](GuestAddr address) {
        (void)retain_object(address);
    });
}

void D3D11Manager::release_bound_objects(const ContextBindings& b) {
    visit_bound_objects(b, [this](GuestAddr address) {
        (void)release_object(address);
    });
}

// -----------------------------------------------------------------------------
// Recordings
// -----------------------------------------------------------------------------

std::unique_ptr<D3D11Manager::DeferredRecording> D3D11Manager::new_recording() {
    return std::make_unique<DeferredRecording>();
}

GuestAddr D3D11Manager::arena_allocate(GuestArena& arena, usize bytes) {
    bytes = std::max<usize>((bytes + 15u) & ~usize{15}, 16u);
    if (!arena.chunks.empty()) {
        auto& chunk = arena.chunks.back();
        if (chunk.size - chunk.used >= bytes) {
            const GuestAddr address = chunk.base + chunk.used;
            chunk.used += bytes;
            return address;
        }
    }
    GuestArena::Chunk chunk{};
    if (bytes <= kArenaChunkBytes) {
        const d3d11::LeafLock::Guard lock(m_arena_pool_lock);
        if (!m_arena_pool.empty()) {
            chunk.base = m_arena_pool.back();
            m_arena_pool.pop_back();
            chunk.size = kArenaChunkBytes;
        }
    }
    if (chunk.base == 0) {
        chunk.size = std::max(kArenaChunkBytes,
                              (bytes + 0xFFFu) & ~usize{0xFFF});
        chunk.base = m_memory.map_first_fit(0x10000000ull, chunk.size,
                                            MemoryProtection::ReadWrite);
        if (chunk.base == 0) {
            d3d11_diag("deferred context: no guest memory for a %zu-byte "
                       "recording chunk", chunk.size);
            return 0;
        }
    }
    chunk.used = bytes;
    arena.chunks.push_back(chunk);
    return chunk.base;
}

void D3D11Manager::hold_recorded_object(DeferredRecording& recording,
                                         GuestAddr address) {
    if (address == 0) return;
    if (!recording.dedupe_holds) {
        if (hold_object(address)) recording.held_objects.push_back(address);
        return;
    }
    const auto [entry, inserted] = recording.held_object_keys.insert(address);
    if (!inserted) return;
    // Allocate both ownership entries before taking a reference. No allocating
    // operation remains after hold_object succeeds in this no-exceptions build.
    auto& held = recording.held_objects;
    if (held.size() == held.capacity()) {
        const usize growth = held.capacity() <= held.max_size() / 2
            ? held.capacity() * 2 : held.max_size();
        held.reserve(std::max<usize>(8, growth));
    }
    if (hold_object(address)) held.push_back(address);
    else recording.held_object_keys.erase(entry);  // invalid addresses stay uncached
}

void D3D11Manager::release_recording(DeferredRecording& recording) {
    // Move everything out first: dropping a reference can release a nested
    // command list, which releases its own recording.
    std::vector<RecordedCall> calls = std::move(recording.calls);
    recording.calls.clear();
    std::vector<GuestAddr> held_objects = std::move(recording.held_objects);
    recording.held_objects.clear();
    recording.held_object_keys.clear();
    std::optional<ContextBindings> initial = std::move(recording.initial);
    recording.initial.reset();
    std::vector<GuestArena::Chunk> chunks = std::move(recording.arena.chunks);
    recording.arena.chunks.clear();
    recording.replay_frame = 0;
    std::vector<ContextBindings> snapshots = std::move(recording.snapshots);
    recording.snapshots.clear();
    recording.runs.clear();
    // Its ops hold their own references on what they name; the buffers its
    // relocations name are held by held_objects, released below.
    recording.translated.reset();
    recording.translated_draws = 0;
    for (const GuestAddr held : held_objects) unhold_object(held);
    if (initial) unhold_bindings(*initial);
    for (const ContextBindings& snapshot : snapshots) unhold_bindings(snapshot);
    for (const auto& chunk : chunks) {
        bool pooled = false;
        if (chunk.size == kArenaChunkBytes) {
            const d3d11::LeafLock::Guard lock(m_arena_pool_lock);
            if (m_arena_pool.size() < kPooledArenaChunks) {
                m_arena_pool.push_back(chunk.base);
                pooled = true;
            }
        }
        if (!pooled) (void)m_memory.unmap_region(chunk.base, chunk.size);
    }
}

// -----------------------------------------------------------------------------
// Recording a call
// -----------------------------------------------------------------------------

/// deferred_context_method's recording state: what its lambdas captured,
/// the call being recorded, and whether it only records.
struct D3D11Manager::DeferredRecord {
    D3D11Manager& manager;
    Marshaler& m;
    DeferredContext& context;
    DeferredRecording& recording;
    GuestAddr self;
    usize slot;
    usize pointer_size;
    RecordedCall call{};
    // true: the call only records. false: it also runs now against the
    // deferred context's own bindings (the state setters).
    bool record_only{true};
    // The immediate context's CS recording (cs_record_call), not a deferred
    // context's: no deferred-context rule applies to it.
    bool immediate{false};

    __attribute__((internal_linkage)) void take(u8 count) {
        call.arg_count = count;
        for (u8 i = 0; i < count; ++i) call.args[i] = m.arg(i + 1u);
        if (manager.m_is_64bit && m.cpu() != nullptr) {
            for (usize i = 0; i < call.xmm.size(); ++i) {
                call.xmm[i] = m.cpu()->sse.xmm[i].u32_[0];
            }
        }
    }
    // Copy what argument @p arg (1-based) points at into the arena, and
    // point the recorded argument at the copy. An unreadable source keeps
    // the guest pointer, so the replay fails the way the call would have.
    __attribute__((internal_linkage)) void copy(u8 arg, usize bytes) {
        const GuestAddr source = static_cast<GuestAddr>(call.args[arg - 1u]);
        if (source == 0 || bytes == 0) return;
        // One host copy when the source and the arena are each one host
        // range (the usual case: a small binding array on the guest stack).
        if (const Byte* from = manager.m_memory.host_ptr(source, bytes)) {
            const GuestAddr copy_address =
                manager.arena_allocate(recording.arena, bytes);
            if (copy_address == 0) return;
            if (Byte* to = manager.m_memory.host_ptr_mut(copy_address, bytes)) {
                std::memcpy(to, from, bytes);
                call.args[arg - 1u] = copy_address;
                return;
            }
            if (manager.m_memory.write_bytes(copy_address, from, bytes)
                    .is_ok()) {
                call.args[arg - 1u] = copy_address;
            }
            return;
        }
        // Binding arrays are small. Avoid a heap allocation for each setter;
        // larger arguments retain the same dynamically sized fallback.
        std::array<u8, 1024> inline_data;
        std::vector<u8> overflow;
        u8* data = inline_data.data();
        if (bytes > inline_data.size()) {
            overflow.resize(bytes);
            data = overflow.data();
        }
        if (manager.m_memory.read_bytes(source, data, bytes).is_err()) return;
        const GuestAddr copy_address =
            manager.arena_allocate(recording.arena, bytes);
        if (copy_address == 0 ||
            manager.m_memory.write_bytes(copy_address, data, bytes).is_err()) {
            return;
        }
        call.args[arg - 1u] = copy_address;
    }
    __attribute__((internal_linkage)) void hold(GuestAddr address) {
        manager.hold_recorded_object(recording, address);
    }
    __attribute__((internal_linkage)) void hold_arg(u8 arg) {
        hold(static_cast<GuestAddr>(call.args[arg - 1u]));
    }
    __attribute__((internal_linkage)) void hold_array(u8 arg, u32 count) {
        const GuestAddr base = static_cast<GuestAddr>(call.args[arg - 1u]);
        if (base == 0) return;
        for (u32 i = 0; i < count; ++i) {
            const auto value = m.read_ptr(base + i * pointer_size);
            if (value.is_ok()) hold(static_cast<GuestAddr>(value.value()));
        }
    }
    __attribute__((internal_linkage)) u32 count_of(u8 arg) {
        const u32 count = static_cast<u32>(call.args[arg - 1u]);
        return count <= kMaxRecordedArray ? count : 0u;
    }
};

/// The calls a deferred context answers without recording; true when
/// @p slot was one of them.
bool D3D11Manager::deferred_answer_unrecorded(Marshaler& m, usize slot,
                                              GuestAddr self,
                                              DeferredContext& context) {
    switch (slot) {
    case 0:
        m.set_return(deferred_query_interface(m, self));
        return true;
    case 1:
        m.set_return(deferred_add_ref(self));
        return true;
    case 2:
        m.set_return(deferred_release(self));
        return true;
    // Measured (a12 [pd] share): a deferred context's private data is its
    // own, not the device's or the immediate context's.
    case 4:
        m.set_return(get_private_data(m, context.private_data));
        return true;
    case 5:
        m.set_return(set_private_data(m, context.private_data));
        return true;
    case 6:
        m.set_return(set_private_data_interface(m, context.private_data));
        return true;
    case 29:
        // GetData: DXGI_ERROR_INVALID_CALL on a deferred context, whatever
        // the arguments, and pData is not written (measured).
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return true;
    case 111:  // Flush
    case 144:  // Flush1
        // Nothing of a deferred context's reaches the GPU before it executes.
        m.set_return(0);
        return true;
    case 112:
        m.set_return(1);  // D3D11_DEVICE_CONTEXT_DEFERRED
        return true;
    case 113:
        m.set_return(context.context_flags);
        return true;
    case 114:
        m.set_return(finish_command_list(m, self));
        return true;
    case 131: {
        // SwapDeviceContextState: a no-op on a deferred context that hands
        // back no previous state (measured: *ppPreviousState = NULL).
        const GuestAddr previous_out = m.arg_ptr(2);
        if (previous_out != 0) (void)m.write_ptr(previous_out, 0);
        m.set_return(0);
        return true;
    }
    case 147:   // Signal
    case 148:   // Wait
        // Learn: "This method only applies to immediate-mode contexts."
        // Measured: DXGI_ERROR_INVALID_CALL, and nothing is recorded.
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return true;
    default:
        break;
    }
    return false;
}

/// The state setters: recorded, and run now on the deferred context too.
void D3D11Manager::deferred_record_setter(DeferredRecord& r) {
    const usize pointer_size = r.pointer_size;
    RecordedCall& call = r.call;
    switch (r.slot) {
    // --- State setters --------------------------------------------------
    case 7: case 16: case 22: case 62: case 66: case 71:   // *SetConstantBuffers
    case 8: case 25: case 31: case 59: case 63: case 67:   // *SetShaderResources
    case 10: case 26: case 32: case 61: case 65: case 70: {  // *SetSamplers
        r.take(3);
        const u32 count = r.count_of(2);
        r.copy(3, count * pointer_size);
        r.hold_array(3, count);
        r.record_only = false;
        break;
    }
    case 119: case 120: case 121: case 122: case 123: case 124: {
        // *SetConstantBuffers1(Start, Num, pp, pFirstConstant, pNumConstants)
        r.take(5);
        const u32 count = r.count_of(2);
        r.copy(3, count * pointer_size);
        r.copy(4, count * sizeof(u32));
        r.copy(5, count * sizeof(u32));
        r.hold_array(3, count);
        r.record_only = false;
        break;
    }
    case 9: case 11: case 23: case 60: case 64: case 69: {
        // *SetShader(pShader, ppClassInstances, NumClassInstances)
        r.take(3);
        r.hold_arg(1);
        const u32 count = r.count_of(3);
        r.copy(2, count * pointer_size);
        r.hold_array(2, count);
        r.record_only = false;
        break;
    }
    case 17:   // IASetInputLayout
    case 43:   // RSSetState
        r.take(1);
        r.hold_arg(1);
        r.record_only = false;
        break;
    case 18: {  // IASetVertexBuffers(Start, Num, pp, pStrides, pOffsets)
        r.take(5);
        const u32 count = r.count_of(2);
        r.copy(3, count * pointer_size);
        r.copy(4, count * sizeof(u32));
        r.copy(5, count * sizeof(u32));
        r.hold_array(3, count);
        r.record_only = false;
        break;
    }
    case 19:   // IASetIndexBuffer(p, Format, Offset)
        r.take(3);
        r.hold_arg(1);
        r.record_only = false;
        break;
    case 24:   // IASetPrimitiveTopology
        r.take(1);
        r.record_only = false;
        break;
    case 30:   // SetPredication(pPredicate, PredicateValue)
    case 36:   // OMSetDepthStencilState(p, StencilRef)
        r.take(2);
        r.hold_arg(1);
        r.record_only = false;
        break;
    case 33: {  // OMSetRenderTargets(Num, pp, pDSV)
        r.take(3);
        const u32 count = r.count_of(1);
        r.copy(2, count * pointer_size);
        r.hold_array(2, count);
        r.hold_arg(3);
        r.record_only = false;
        break;
    }
    case 34: {
        // OMSetRenderTargetsAndUnorderedAccessViews(NumRTVs, ppRTV, pDSV,
        // UAVStartSlot, NumUAVs, ppUAV, pUAVInitialCounts)
        r.take(7);
        const bool keep_rtvs =
            static_cast<u32>(call.args[0]) == kKeepBindings;
        const bool keep_uavs =
            static_cast<u32>(call.args[4]) == kKeepBindings;
        const u32 rtvs = keep_rtvs ? 0u : r.count_of(1);
        const u32 uavs = keep_uavs ? 0u : r.count_of(5);
        r.copy(2, rtvs * pointer_size);
        r.hold_array(2, rtvs);
        if (!keep_rtvs) r.hold_arg(3);
        r.copy(6, uavs * pointer_size);
        r.hold_array(6, uavs);
        r.copy(7, uavs * sizeof(u32));
        r.record_only = false;
        break;
    }
    case 35:   // OMSetBlendState(p, BlendFactor[4], SampleMask)
        r.take(3);
        r.hold_arg(1);
        r.copy(2, 4 * sizeof(float));
        r.record_only = false;
        break;
    case 37: {  // SOSetTargets(Num, pp, pOffsets)
        r.take(3);
        const u32 count = r.count_of(1);
        r.copy(2, count * pointer_size);
        r.hold_array(2, count);
        r.copy(3, count * sizeof(u32));
        r.record_only = false;
        break;
    }
    case 44:   // RSSetViewports(Num, D3D11_VIEWPORT*): 6 floats each
        r.take(2);
        r.copy(2, r.count_of(1) * 24u);
        r.record_only = false;
        break;
    case 45:   // RSSetScissorRects(Num, D3D11_RECT*)
        r.take(2);
        r.copy(2, r.count_of(1) * 16u);
        r.record_only = false;
        break;
    case 68: {  // CSSetUnorderedAccessViews(Start, Num, pp, pInitialCounts)
        r.take(4);
        const u32 count = r.count_of(2);
        r.copy(3, count * pointer_size);
        r.hold_array(3, count);
        r.copy(4, count * sizeof(u32));
        r.record_only = false;
        break;
    }
    case 110:  // ClearState
        r.take(0);
        r.record_only = false;
        break;
    default:
        break;
    }
}

/// ExecuteCommandList on a deferred context (slot 58).
void D3D11Manager::deferred_record_execute_list(DeferredRecord& r) {
    Marshaler& m = r.m;
    const GuestAddr self = r.self;
    DeferredRecording& recording = r.recording;
    RecordedCall& call = r.call;
    // ExecuteCommandList on a deferred context records the list; the
    // context's own state then goes where the executing context's would
    // (Learn: RestoreContextState FALSE leaves the default state).
    r.take(2);
    if (!m_command_lists.contains(static_cast<GuestAddr>(call.args[0]))) {
        m.set_return(0);
        return;
    }
    r.hold_arg(1);
    const CommandList* nested =
        m_command_lists.find_live(static_cast<GuestAddr>(call.args[0]));
    if (nested != nullptr && nested->recording &&
        nested->recording->has_counting_queries) {
        // Nested query effects are execution-order effects, not saved
        // bindings. Replay the rest rather than freezing an unknown bracket.
        recording.has_counting_queries = true;
        recording.translate_stopped = true;
    }
    recording.calls.push_back(std::move(call));
    // Its replay saves and restores the executing context's bindings.
    note_recorded_call(recording, self, RecordedCallKind::Dependent);
    if (static_cast<u32>(recording.calls.back().args[1]) == 0) {
        clear_context_state(self);
    }
    m.set_return(0);
}

/// The commands: recorded, nothing happens now.
void D3D11Manager::deferred_record_command(DeferredRecord& r) {
    Marshaler& m = r.m;
    const usize slot = r.slot;
    const GuestAddr self = r.self;
    DeferredContext& context = r.context;
    DeferredRecording& recording = r.recording;
    RecordedCall& call = r.call;
    switch (slot) {
    // --- Commands: recorded, nothing happens now ---------------------------
    case 12: r.take(3); break;   // DrawIndexed
    case 13: r.take(2); break;   // Draw
    case 20: r.take(5); break;   // DrawIndexedInstanced
    case 21: r.take(4); break;   // DrawInstanced
    case 38: r.take(0); break;   // DrawAuto
    case 41: r.take(3); break;   // Dispatch
    case 39:   // DrawIndexedInstancedIndirect(pArgs, Offset)
    case 40:   // DrawInstancedIndirect
    case 42:   // DispatchIndirect
        r.take(2);
        r.hold_arg(1);
        break;
    case 27:   // Begin
    case 28: { // End
        r.take(1);
        r.hold_arg(1);
        const GuestAddr async = static_cast<GuestAddr>(call.args[0]);
        const Query* query = m_queries.find_live(async);
        const auto state = m_context_states.find(self);
        const bool bound_predicate = state != m_context_states.end() &&
                                     async != 0 && state->second.predicate == async;
        // The same immutable type/owner/predication rules as query_begin/end,
        // without issuing or resetting the actual query while recording.
        if (query != nullptr && query->device_owner == context.device_owner &&
            !bound_predicate && query_counts_work(query->query_type)) {
            recording.has_counting_queries = true;
            if (slot == 27) context.recording_queries.insert(async);
            else context.recording_queries.erase(async);
        }
        break;
    }
    case 54:   // GenerateMips(pSRV)
    case 117:  // DiscardResource
    case 118:  // DiscardView
        r.take(1);
        r.hold_arg(1);
        break;
    case 46:    // CopySubresourceRegion(pDst, Sub, X, Y, Z, pSrc, Sub, pBox)
    case 115:   // CopySubresourceRegion1(..., CopyFlags)
        r.take(slot == 46 ? 8 : 9);
        r.hold_arg(1);
        r.hold_arg(6);
        r.copy(8, 6 * sizeof(u32));
        break;
    case 47:   // CopyResource(pDst, pSrc)
        r.take(2);
        r.hold_arg(1);
        r.hold_arg(2);
        break;
    case 48:    // UpdateSubresource
    case 116:   // UpdateSubresource1
        record_update_subresource(m, slot, recording, call, !r.immediate);
        break;
    case 49:   // CopyStructureCount(pDstBuffer, Offset, pSrcView)
        r.take(3);
        r.hold_arg(1);
        r.hold_arg(3);
        break;
    case 50:   // ClearRenderTargetView(pRTV, ColorRGBA[4])
    case 51:   // ClearUnorderedAccessViewUint(pUAV, Values[4])
    case 52:   // ClearUnorderedAccessViewFloat
        r.take(2);
        r.hold_arg(1);
        r.copy(2, 16);
        break;
    case 53:   // ClearDepthStencilView(pDSV, Flags, FLOAT Depth, UINT8 Stencil)
        r.take(4);
        r.hold_arg(1);
        break;
    case 55:   // SetResourceMinLOD(pResource, FLOAT MinLOD)
        r.take(2);
        r.hold_arg(1);
        break;
    case 57:   // ResolveSubresource(pDst, Sub, pSrc, Sub, Format)
        r.take(5);
        r.hold_arg(1);
        r.hold_arg(3);
        break;
    case 132: {  // ClearView(pView, Color[4], pRects, NumRects)
        r.take(4);
        r.hold_arg(1);
        r.copy(2, 16);
        r.copy(3, r.count_of(4) * 16u);
        break;
    }
    case 133:  // DiscardView1(pView, pRects, NumRects)
        r.take(3);
        r.hold_arg(1);
        r.copy(2, r.count_of(3) * 16u);
        break;
    default:
        break;
    }
}

/// CopyTiles, UpdateTiles, ResizeTilePool and TiledResourceBarrier; false
/// when the call was refused (the HRESULT is set).
bool D3D11Manager::deferred_record_tiles(DeferredRecord& r) {
    Marshaler& m = r.m;
    RecordedCall& call = r.call;
    switch (r.slot) {
    case 136: {  // CopyTiles(pRes, pCoord, pSize, pBuffer, UINT64, Flags)
        r.take(m_is_64bit ? 6 : 7);
        r.hold_arg(1);
        r.hold_arg(4);
        r.copy(2, 16);
        r.copy(3, 16);
        break;
    }
    case 137: {  // UpdateTiles(pRes, pCoord, pSize, pSourceTileData, Flags)
        r.take(5);
        r.hold_arg(1);
        // Every tile of the region is read from pSourceTileData: copied now,
        // like UpdateSubresource's source.
        u64 tiles = 0;
        const GuestAddr size_address = static_cast<GuestAddr>(call.args[2]);
        if (size_address != 0) {
            const auto count = m_memory.read_u32(size_address);
            const auto box = m_memory.read_u32(size_address + 4);
            const auto width = m_memory.read_u32(size_address + 8);
            const auto extents = m_memory.read_u32(size_address + 12);
            if (count.is_ok() && box.is_ok() && width.is_ok() &&
                extents.is_ok()) {
                tiles = box.value() != 0
                            ? static_cast<u64>(width.value()) *
                                  (extents.value() & 0xFFFFu) *
                                  (extents.value() >> 16)
                            : count.value();
            }
        }
        r.copy(2, 16);
        r.copy(3, 16);
        if (tiles != 0 && tiles <= (u64{1} << 12)) {
            r.copy(4, static_cast<usize>(tiles * ::vitreo::graphics::BACKEND_TILE_BYTES));
        }
        break;
    }
    case 138: {  // ResizeTilePool(pTilePool, UINT64 NewSizeInBytes)
        r.take(m_is_64bit ? 2 : 3);
        const u64 bytes = arg_u64(m, 2);
        auto pool = m_buffers.find_live(static_cast<GuestAddr>(call.args[0]));
        if (pool == nullptr || !pool->tile_pool ||
            bytes % ::vitreo::graphics::BACKEND_TILE_BYTES != 0 ||
            bytes > 0xFFFFFFFFull) {
            m.set_return(d3d11::E_INVALIDARG);
            return false;
        }
        r.hold_arg(1);
        break;
    }
    case 139:  // TiledResourceBarrier(pBefore, pAfter)
        r.take(2);
        r.hold_arg(1);
        r.hold_arg(2);
        break;
    default:
        break;
    }
    return true;
}

bool D3D11Manager::deferred_context_method(Marshaler& m, usize slot,
                                           GuestAddr self) {
    auto found = m_deferred_contexts.find_live(self);
    if (found == nullptr) return false;
    DeferredContext& context = (*found);
    // Even an unrecorded context operation must not carry a cached capture
    // across a possible state change. Only consecutive draw entry points reuse.
    if (slot != 12 && slot != 13 && slot != 20 && slot != 21 &&
        slot != 39 && slot != 40 && context.recording) {
        context.recording->repeat_valid = false;
    }
    if (deferred_answer_unrecorded(m, slot, self, context)) return true;

    DeferredRecord r{*this, m, context, *context.recording, self, slot,
                     m_is_64bit ? 8u : 4u};
    r.call.slot = static_cast<u16>(slot);
    switch (slot) {
    // --- State setters --------------------------------------------------
    case 7: case 16: case 22: case 62: case 66: case 71:   // *SetConstantBuffers
    case 8: case 25: case 31: case 59: case 63: case 67:   // *SetShaderResources
    case 10: case 26: case 32: case 61: case 65: case 70:  // *SetSamplers
    case 119: case 120: case 121: case 122: case 123: case 124:
    case 9: case 11: case 23: case 60: case 64: case 69:   // *SetShader
    case 17:   // IASetInputLayout
    case 43:   // RSSetState
    case 18:   // IASetVertexBuffers
    case 19:   // IASetIndexBuffer
    case 24:   // IASetPrimitiveTopology
    case 30:   // SetPredication
    case 36:   // OMSetDepthStencilState
    case 33:   // OMSetRenderTargets
    case 34:   // OMSetRenderTargetsAndUnorderedAccessViews
    case 35:   // OMSetBlendState
    case 37:   // SOSetTargets
    case 44:   // RSSetViewports
    case 45:   // RSSetScissorRects
    case 68:   // CSSetUnorderedAccessViews
    case 110:  // ClearState
        deferred_record_setter(r);
        break;
    case 58:   // ExecuteCommandList
        deferred_record_execute_list(r);
        return true;

    // --- Commands: recorded, nothing happens now ---------------------------
    case 12: case 13: case 20: case 21: case 38: case 41:   // draws, Dispatch
    case 39: case 40: case 42:   // the indirect draws, DispatchIndirect
    case 27: case 28:            // Begin, End
    case 54: case 117: case 118: // GenerateMips, DiscardResource, DiscardView
    case 46: case 115:           // CopySubresourceRegion(1)
    case 47:                     // CopyResource
    case 48: case 116:           // UpdateSubresource(1)
    case 49:                     // CopyStructureCount
    case 50: case 51: case 52:   // ClearRenderTargetView, ClearUAV*
    case 53:                     // ClearDepthStencilView
    case 55:                     // SetResourceMinLOD
    case 57:                     // ResolveSubresource
    case 132:                    // ClearView
    case 133:                    // DiscardView1
        deferred_record_command(r);
        break;

    case 14:
        m.set_return(deferred_map(m, self, context));
        return true;
    case 15: {
        // Unmap. The upload was recorded by the Map and reads the block
        // when the list executes, so this only ends the mapping.
        const auto key = std::make_pair(m.arg_ptr(1),
                                        static_cast<u32>(m.arg(2)));
        auto mapping = context.mappings.find(key);
        if (mapping != context.mappings.end()) mapping->second.mapped = false;
        m.set_return(0);
        return true;
    }
    // --- Tiled resources (d3d11_tiled.cpp) ----------------------------------
    // Measured (d3d11_tiled_probe [data] D): on a deferred context the
    // runtime's command lists (DriverCommandLists FALSE) refuse
    // UpdateTileMappings and CopyTileMappings with E_INVALIDARG whatever the
    // arguments, record nothing; ResizeTilePool answers S_OK and resizes when
    // the list executes; UpdateTiles, CopyTiles and TiledResourceBarrier
    // take effect when it executes.
    case 134:  // UpdateTileMappings
    case 135:  // CopyTileMappings
        m.set_return(d3d11::E_INVALIDARG);
        return true;
    case 136:  // CopyTiles
    case 137:  // UpdateTiles
    case 138:  // ResizeTilePool
    case 139:  // TiledResourceBarrier
        if (!deferred_record_tiles(r)) return true;
        break;

    default:
        // Getters and annotation markers answer from this context.
        return false;
    }
    // An eligible draw is translated now, against the deferred context's
    // bindings of this point; the call is recorded either way.
    const bool translated = translatable_draw_slot(slot) &&
                            translate_deferred_draw(context, self, r.call);
    r.recording.calls.push_back(std::move(r.call));
    note_recorded_call(
        r.recording, self,
        translated ? RecordedCallKind::Translated
        : !r.record_only && !setter_with_effects(slot)
            ? RecordedCallKind::Setter
        : binding_independent_slot(slot) ? RecordedCallKind::Independent
                                         : RecordedCallKind::Dependent);
    if (r.record_only) {
        m.set_return(0);
        return true;
    }
    return false;
}

// -----------------------------------------------------------------------------
// The immediate context's CS worker (d3d11_cs_thread.cpp): its calls are
// recorded with the deferred recorder's rules -- the same arguments, pointee
// copies and internal references -- into the queue's open chunk.
// -----------------------------------------------------------------------------

GuestAddr D3D11Manager::cs_new_replay_frame(DeferredRecording& chunk) {
    return arena_allocate(chunk.arena, kReplayFrameBytes);
}

bool D3D11Manager::cs_record_call(Marshaler& m, usize slot, GuestAddr self,
                                  DeferredRecording& chunk,
                                  DeferredContext& rules) {
    DeferredRecord r{*this, m, rules, chunk, self, slot, m_is_64bit ? 8u : 4u};
    r.call.slot = static_cast<u16>(slot);
    r.immediate = true;
    switch (slot) {
    case 7: case 16: case 22: case 62: case 66: case 71:
    case 8: case 25: case 31: case 59: case 63: case 67:
    case 10: case 26: case 32: case 61: case 65: case 70:
    case 119: case 120: case 121: case 122: case 123: case 124:
    case 9: case 11: case 23: case 60: case 64: case 69:
    case 17: case 43: case 18: case 19: case 24: case 30: case 36:
    case 33: case 34: case 35: case 37: case 44: case 45: case 68:
    case 110:
        // Recorded only: the immediate context's state changes when the
        // worker replays the setter (record_only is the deferred context's).
        deferred_record_setter(r);
        break;
    case 27:   // Begin(pAsync)
    case 28:   // End(pAsync)
        // The query's state moves when the call is replayed.
        r.take(1);
        r.hold_arg(1);
        break;
    case 58:   // ExecuteCommandList(pCommandList, RestoreContextState)
        r.take(2);
        r.hold_arg(1);
        break;
    case 12: case 13: case 20: case 21: case 38: case 41:
    case 39: case 40: case 42:
    case 54: case 117: case 118:
    case 46: case 115: case 47:
    case 48: case 116:
    case 49: case 50: case 51: case 52: case 53:
    case 55: case 57: case 132: case 133:
        deferred_record_command(r);
        break;
    default:
        return false;
    }
    chunk.calls.push_back(r.call);
    // A copy into a ring buffer is a GPU write a later WRITE_NO_OVERWRITE
    // must show (map_buffer's map_waits_for_gpu): that Map drains.
    if (slot == 46 || slot == 115 || slot == 47 || slot == 49) {
        Buffer* const destination =
            m_buffers.find_live(static_cast<GuestAddr>(r.call.args[0]));
        if (destination != nullptr && destination->ring) {
            destination->cs_mapping.gpu_write_queued = true;
        }
    } else if (slot == 58) {
        m_cs_list_queued = true;
    }
    return true;
}

void D3D11Manager::record_update_subresource(Marshaler& m, usize slot,
                                             DeferredRecording& recording,
                                             RecordedCall& call,
                                             bool deferred) {
    // UpdateSubresource(pDst, Sub, pDstBox, pSrcData, SrcRowPitch,
    // SrcDepthPitch[, CopyFlags]). Learn: "When UpdateSubresource returns,
    // the application is free to change or even free the data pointed to by
    // pSrcData", so the source is copied now.
    call.arg_count = slot == 48 ? 6 : 7;
    for (u8 i = 0; i < call.arg_count; ++i) call.args[i] = m.arg(i + 1u);
    const GuestAddr resource = static_cast<GuestAddr>(call.args[0]);
    const u32 subresource = static_cast<u32>(call.args[1]);
    const GuestAddr box_address = static_cast<GuestAddr>(call.args[2]);
    GuestAddr source = static_cast<GuestAddr>(call.args[3]);
    const u32 row_pitch = static_cast<u32>(call.args[4]);
    const u32 depth_pitch = static_cast<u32>(call.args[5]);
    hold_recorded_object(recording, resource);

    std::array<u32, 6> box{};
    bool have_box = box_address != 0;
    for (usize i = 0; have_box && i < box.size(); ++i) {
        const auto field = m_memory.read_u32(box_address + i * sizeof(u32));
        if (field.is_err()) have_box = false;
        else box[i] = field.value();
    }
    if (have_box) {
        const GuestAddr copy_address =
            arena_allocate(recording.arena, sizeof(box));
        if (copy_address != 0 &&
            m_memory.write_bytes(copy_address,
                                 reinterpret_cast<const u8*>(box.data()),
                                 sizeof(box)).is_ok()) {
            call.args[2] = copy_address;
        }
    }
    if (source == 0) return;

    // The bytes the method reads from pSrcData, and -- Learn (UpdateSubresource,
    // "Calling UpdateSubresource on a Deferred Context") -- where they start.
    // Without driver command lists (Vitreo reports DriverCommandLists FALSE,
    // d3d11::kDriverCommandLists) the runtime "inappropriately applies that
    // destination-box offset to the pSrcData parameter": front * SrcDepthPitch
    // + top * SrcRowPitch + left * element size, in blocks for a
    // block-compressed format. Apps detect this through FEATURE_THREADING and
    // compensate, so it must happen. Measured: UpdateSubresource does it (a
    // buffer box at byte 8 reads pSrcData + 8; a texture box at (1,1) with a
    // 64-byte pitch reads pSrcData + 68), UpdateSubresource1 does not.
    const bool offset_quirk = deferred && slot == 48 && have_box &&
                              !d3d11::kDriverCommandLists;
    usize extent = 0;
    usize quirk_offset = 0;
    if (auto buffer = m_buffers.find_live(resource); buffer != nullptr) {
        const u32 width = buffer->desc.byte_width;
        if (have_box) {
            extent = box[3] > box[0] ? std::min(box[3], width) - std::min(box[0], box[3]) : 0u;
            quirk_offset = static_cast<usize>(box[0]) +
                           static_cast<usize>(box[1]) * row_pitch +
                           static_cast<usize>(box[2]) * depth_pitch;
        } else {
            extent = width;
        }
    } else if (auto texture = m_textures.find_live(resource);
               texture != nullptr) {
        // A DEFAULT texture keeps no CPU layout, so the subresource's extent
        // comes from the description, as update_texture_box computes it.
        const Texture2D& t = (*texture);
        const bool volume = t.volume;
        const u32 dxgi_format = volume ? t.volume_desc.format : t.desc.format;
        const u32 mips = volume ? t.volume_desc.mip_levels : t.desc.mip_levels;
        const u32 count = volume ? mips : mips * t.desc.array_size;
        const u32 mip = mips != 0 ? subresource % mips : 0u;
        const auto format = ::vitreo::graphics::format_table(backend_format(dxgi_format));
        const u32 left = have_box ? box[0] : 0u;
        const u32 top = have_box ? box[1] : 0u;
        const u32 front = have_box ? box[2] : 0u;
        const u32 right = have_box ? box[3]
            : std::max(1u, (volume ? t.volume_desc.width : t.desc.width) >> mip);
        const u32 bottom = have_box ? box[4]
            : std::max(1u, (volume ? t.volume_desc.height : t.desc.height) >> mip);
        const u32 back = have_box ? box[5]
            : volume ? std::max(1u, t.volume_desc.depth >> mip) : 1u;
        if (subresource < count && right > left && bottom > top &&
            back > front) {
            const u32 block = format.is_compressed
                ? ::vitreo::graphics::compressed_block_bytes(backend_format(dxgi_format))
                : 0u;
            // The guest layout's element (a packed 4:2:2 pixel is half a
            // host texel, staging_bytes_per_pixel).
            const usize element =
                format.is_compressed
                    ? block
                    : staging_bytes_per_pixel(dxgi_format,
                                              format.bytes_per_pixel);
            const usize rows = format.is_compressed ? (bottom - top + 3u) / 4u
                                                    : dxgi_subresource_rows(
                                                          dxgi_format,
                                                          bottom - top);
            const usize row_bytes =
                (format.is_compressed ? (right - left + 3u) / 4u
                                      : right - left) * element;
            const usize pitch = row_pitch != 0 ? row_pitch : row_bytes;
            const usize plane = depth_pitch != 0 ? depth_pitch : pitch * rows;
            extent = static_cast<usize>(back - front - 1u) * plane +
                     (rows - 1u) * pitch + row_bytes;
            quirk_offset =
                static_cast<usize>(front) * depth_pitch +
                static_cast<usize>(format.is_compressed ? top / 4u : top) *
                    row_pitch +
                static_cast<usize>(format.is_compressed ? left / 4u : left) *
                    element;
        }
    }
    if (offset_quirk) {
        source += quirk_offset;
        call.args[3] = source;
    }
    if (extent == 0) return;
    std::vector<u8> data(extent);
    if (m_memory.read_bytes(source, data.data(), extent).is_err()) return;
    const GuestAddr copy_address = arena_allocate(recording.arena, extent);
    if (copy_address == 0 ||
        m_memory.write_bytes(copy_address, data.data(), extent).is_err()) {
        return;
    }
    call.args[3] = copy_address;
}

u32 D3D11Manager::deferred_map(Marshaler& m, GuestAddr self,
                               DeferredContext& context) {
    // Map(pResource, Subresource, MapType, MapFlags, pMappedResource).
    // Learn (Map): on a deferred context "you can only pass
    // D3D11_MAP_WRITE_DISCARD, D3D11_MAP_WRITE_NO_OVERWRITE, or both".
    // Measured (d3d11_deferred_rules_probe [map], a12 [def]):
    //   * any other type, any MapFlags (DO_NOT_WAIT too), a NULL
    //     pMappedResource, a subresource out of range, and every non-DYNAMIC
    //     resource: E_INVALIDARG;
    //   * WRITE_NO_OVERWRITE before a WRITE_DISCARD of the resource in this
    //     recording, and any WRITE_NO_OVERWRITE of a texture:
    //     D3D11_ERROR_DEFERRED_CONTEXT_MAP_WITHOUT_INITIAL_DISCARD; the
    //     requirement starts over at FinishCommandList;
    //   * a failure writes pData = NULL.
    // A WRITE_DISCARD hands out fresh memory owned by the recording and
    // records the upload; NO_OVERWRITE hands out the same memory again. The
    // upload copies the block when the list EXECUTES, so every recorded use
    // sees what the application wrote into it (measured: a copy recorded
    // between the DISCARD and a NO_OVERWRITE write sees that write), and the
    // immediate context sees nothing until then.
    const GuestAddr resource = m.arg_ptr(1);
    const u32 subresource = static_cast<u32>(m.arg(2));
    const u32 map_type = static_cast<u32>(m.arg(3));
    const u32 map_flags = static_cast<u32>(m.arg(4));
    const GuestAddr mapped_out = m.arg_ptr(5);
    const auto fail = [&](u32 hr) {
        if (mapped_out != 0) (void)m.write_ptr(mapped_out, 0);
        return hr;
    };
    const GuestAddr owner = m_interfaces.find(self)->second.owner;
    auto buffer = m_buffers.find_live(resource);
    auto texture = m_textures.find_live(resource);
    const bool is_buffer = buffer != nullptr;
    const bool is_texture = !is_buffer && texture != nullptr;
    if (mapped_out == 0 || (!is_buffer && !is_texture) || map_flags != 0 ||
        (map_type != D3D11_MAP_WRITE_DISCARD &&
         map_type != D3D11_MAP_WRITE_NO_OVERWRITE)) {
        return fail(d3d11::E_INVALIDARG);
    }
    usize bytes = 0;
    u32 row_pitch = 0;
    u32 depth_pitch = 0;
    if (is_buffer) {
        const auto& desc = buffer->desc;
        if (buffer->device_owner != owner ||
            desc.usage != D3D11_USAGE_DYNAMIC ||
            (desc.cpu_access_flags & D3D11_CPU_ACCESS_WRITE) == 0 ||
            subresource != 0) {
            return fail(d3d11::E_INVALIDARG);
        }
        // Measured: a deferred buffer Map reports both pitches as 0.
        bytes = desc.byte_width;
    } else {
        const auto& desc = texture->desc;
        if (texture->device_owner != owner ||
            desc.usage != D3D11_USAGE_DYNAMIC ||
            (desc.cpu_access_flags & D3D11_CPU_ACCESS_WRITE) == 0 ||
            subresource >= texture->subresources.size()) {
            return fail(d3d11::E_INVALIDARG);
        }
        if (map_type == D3D11_MAP_WRITE_NO_OVERWRITE) {
            return fail(kMapWithoutInitialDiscard);
        }
        // The pitches of the subresource's layout, which the replayed Map
        // hands back too. (WARP measured 0 for both here, as for a buffer;
        // a texture written with a 0 row pitch would lose every row but the
        // first, so the real layout is reported.) A texture created with
        // 64K_STANDARD_SWIZZLE maps swizzled on the immediate context, so
        // the recorded block is that image and the replay copies it as is.
        const auto layout = mapped_image_layout((*texture), subresource);
        if (layout.kind == MappedImageLayout::Kind::None) {
            return fail(d3d11::E_INVALIDARG);
        }
        bytes = layout.size;
        row_pitch = layout.row_pitch;
        depth_pitch = layout.depth_pitch;
    }
    const auto key = std::make_pair(resource, subresource);
    auto mapping = context.mappings.find(key);
    GuestAddr block = 0;
    if (map_type == D3D11_MAP_WRITE_NO_OVERWRITE) {
        if (mapping == context.mappings.end()) {
            return fail(kMapWithoutInitialDiscard);
        }
        block = mapping->second.block;
    } else {
        DeferredRecording& recording = *context.recording;
        block = arena_allocate(recording.arena, bytes);
        if (block == 0) return fail(d3d11::E_OUTOFMEMORY);
        RecordedCall upload{};
        upload.slot = kUploadMappedBlock;
        upload.arg_count = 4;
        upload.args = {resource, subresource, block, bytes};
        hold_recorded_object(recording, resource);
        recording.calls.push_back(std::move(upload));
        note_recorded_call(recording, self, RecordedCallKind::Independent);
    }
    context.mappings[key] = DeferredContext::Mapping{block, true};
    const usize pointer_size = m_is_64bit ? 8u : 4u;
    if (m.write_ptr(mapped_out, block).is_err() ||
        m_memory.write_u32(mapped_out + pointer_size, row_pitch).is_err() ||
        m_memory.write_u32(mapped_out + pointer_size + 4u, depth_pitch)
            .is_err()) {
        return d3d11::E_INVALIDARG;
    }
    return d3d11::S_OK;
}

// -----------------------------------------------------------------------------
// FinishCommandList / ExecuteCommandList
// -----------------------------------------------------------------------------

// DIAGNOSTIC (d3d11_capture.hpp): hand a finished recording to the capture.
void D3D11Manager::capture_finished_list(GuestAddr self, GuestAddr address,
                                         u32 restore_state,
                                         const DeferredRecording& recording) {
    d3d11::capture::List list;
    list.list = address;
    list.context = self;
    list.restore = restore_state;
    list.has_initial_state = recording.initial.has_value() ? 1u : 0u;
    list.calls.reserve(recording.calls.size());
    for (const RecordedCall& call : recording.calls) {
        d3d11::capture::Call out;
        out.slot = call.slot;
        out.arg_count = call.arg_count;
        out.args = call.args;
        out.xmm = call.xmm;
        list.calls.push_back(out);
    }
    for (const GuestArena::Chunk& chunk : recording.arena.chunks) {
        d3d11::capture::Chunk out;
        out.base = chunk.base;
        out.bytes.resize(chunk.used);
        if (chunk.used != 0 &&
            m_memory.read_bytes(chunk.base,
                                reinterpret_cast<Byte*>(out.bytes.data()),
                                out.bytes.size()).is_err()) {
            out.bytes.clear();
        }
        list.chunks.push_back(std::move(out));
    }
    list.held.assign(recording.held_objects.begin(),
                     recording.held_objects.end());
    // An object the journal lacks (created before it, or by a swap chain):
    // described from its record where the record carries the whole
    // description.
    const auto synthesize = [](void* user, u64 object,
                               d3d11::capture::Object& out) -> bool {
        auto& self_manager = *static_cast<D3D11Manager*>(user);
        const GuestAddr at = static_cast<GuestAddr>(object);
        const auto words = [&out](u16 slot, std::initializer_list<u32> values) {
            out.slot = slot;
            out.arg_count = 3;
            out.args = {};
            out.args[0] = 1;  // blob 0: the description
            std::vector<u8> desc(values.size() * 4u);
            usize i = 0;
            for (const u32 v : values) std::memcpy(desc.data() + 4u * i++, &v, 4);
            out.blobs = {std::move(desc)};
        };
        if (const Buffer* b = self_manager.m_buffers.find_live(at)) {
            const auto& d = b->desc;
            words(3, {d.byte_width, d.usage, d.bind_flags, d.cpu_access_flags,
                      d.misc_flags, d.structure_byte_stride});
            return true;
        }
        if (const Texture2D* t = self_manager.m_textures.find_live(at)) {
            if (t->volume) {
                const auto& d = t->volume_desc;
                words(6, {d.width, d.height, d.depth, d.mip_levels, d.format,
                          d.usage, d.bind_flags, d.cpu_access_flags,
                          d.misc_flags});
                return true;
            }
            if (t->dxgi_surface_interface == 0) return false;  // 1D
            const auto& d = t->desc;
            words(5, {d.width, d.height, d.mip_levels, d.array_size, d.format,
                      d.sample_count, d.sample_quality, d.usage, d.bind_flags,
                      d.cpu_access_flags, d.misc_flags});
            return true;
        }
        return false;
    };
    d3d11::capture::note_list(std::move(list), synthesize, this);
}

u32 D3D11Manager::finish_command_list(Marshaler& m, GuestAddr self) {
    // FinishCommandList(RestoreDeferredContextState, ppCommandList).
    const u32 restore_state = m.arg32(1);
    const GuestAddr list_out = m.arg_ptr(2);
    // Measured: a NULL ppCommandList is E_POINTER.
    if (list_out == 0) return d3d11::E_POINTER;
    (void)m.write_ptr(list_out, 0);
    auto found = m_deferred_contexts.find_live(self);
    if (found == nullptr) return DXGI_ERROR_INVALID_CALL;
    DeferredContext& context = (*found);
    const GuestAddr frame =
        arena_allocate(context.recording->arena, kReplayFrameBytes);
    const GuestAddr address =
        frame != 0 ? allocate_object(m_command_list_vtable) : 0;
    if (address == 0) return d3d11::E_OUTOFMEMORY;
    context.recording->replay_frame = frame;
    // The translated draws' ops are complete (a list is immutable, Learn
    // FinishCommandList); only a closed list splices.
    if (context.recording->translated) {
        context.last_translated_ops = context.recording->translated->operation_count();
        context.last_translated_relocs = context.recording->translated->relocation_count();
        (void)context.recording->translated->close();
    }
    if (d3d11::capture::capturing()) {
        capture_finished_list(self, address, restore_state,
                              *context.recording);
    }
    CommandList list{};
    list.interface_address = address;
    list.device_owner = context.device_owner;
    list.context_flags = context.context_flags;
    list.recording = std::move(context.recording);
    const usize calls = list.recording->calls.size();
    m_command_lists.emplace(address, std::move(list));
    const auto device = m_devices.find(context.device_owner);
    if (device != m_devices.end()) {
        (void)add_ref(device->second.device_interface);
    }
    // The next list starts over: no WRITE_DISCARD has happened in it yet.
    context.mappings.clear();
    context.recording = new_recording();
    if (restore_state == 0) {
        // Learn: FALSE returns the deferred context to its default state.
        clear_context_state(self);
    } else {
        // TRUE keeps it -- and the next list starts from it.
        const ContextBindings& now = m_context_states[self];
        context.recording->initial = now;
        hold_bindings(now);
    }
    if (m.write_ptr(list_out, address).is_err()) {
        (void)release_object(address);
        return d3d11::E_POINTER;
    }
    d3d11_diag("ID3D11DeviceContext::FinishCommandList -> 0x%llx (%zu calls, "
               "restore=%u)",
               static_cast<unsigned long long>(address), calls, restore_state);
    return d3d11::S_OK;
}

u64 D3D11Manager::replay_call(GuestAddr context, const RecordedCall& call,
                              GuestAddr frame) {
    cpu::CpuState cpu{};
    if (m_is_64bit) {
        cpu.init_long_mode();
    } else {
        cpu.init_protected_mode();
    }
    return replay_call_with(cpu, context, call, frame);
}

u64 D3D11Manager::replay_call_with(cpu::CpuState& cpu, GuestAddr context,
                                   const RecordedCall& call, GuestAddr frame) {
    // Rebuild the guest call frame the thunk would have seen and dispatch it.
    cpu.gpr.rax = 0;
    if (m_is_64bit) {
        cpu.gpr.rsp = frame;
        cpu.gpr.rcx = context;
        const std::array<u64*, 3> registers{&cpu.gpr.rdx, &cpu.gpr.r8,
                                            &cpu.gpr.r9};
        for (u8 i = 0; i < call.arg_count; ++i) {
            if (i < registers.size()) {
                *registers[i] = call.args[i];
            } else {
                // Marshaler::arg: argument n >= 4 lives at RSP + 0x28 + 8(n-4).
                (void)m_memory.write_u64(frame + 0x28 + (i - 3u) * 8u,
                                         call.args[i]);
            }
        }
        for (usize i = 0; i < call.xmm.size(); ++i) {
            cpu.sse.xmm[i].u32_[0] = call.xmm[i];
        }
    } else {
        cpu.gpr.rsp = frame;
        // stdcall: argument n at ESP + 4 + 4n.
        (void)m_memory.write_u32(frame + 4, static_cast<u32>(context));
        for (u8 i = 0; i < call.arg_count; ++i) {
            (void)m_memory.write_u32(frame + 8 + i * 4u,
                                     static_cast<u32>(call.args[i]));
        }
    }
    Marshaler m(m_memory);
    m.attach_cpu(cpu);
    impl_ContextMethod(m, call.slot);
    return cpu.gpr.rax;
}

void D3D11Manager::replay_recorded(GuestAddr context, const RecordedCall& call,
                                   GuestAddr frame) {
    if (call.slot == kUploadMappedBlock) {
        replay_mapped_upload(context, call, frame);
    } else if (call.slot == kCsRetarget || call.slot == kCsMapState) {
        cs_replay_buffer_op(call);
    } else if (call.slot == kDebugMarker) {
        std::string label(static_cast<usize>(call.args[2]), '\0');
        if (!label.empty() &&
            m_memory.read_bytes(static_cast<GuestAddr>(call.args[1]),
                                reinterpret_cast<Byte*>(label.data()),
                                label.size()).is_err()) {
            label.clear();
        }
        emit_debug_marker(static_cast<DebugMarkerKind>(call.args[0]), label);
    } else {
        (void)replay_call(context, call, frame);
    }
}

// -----------------------------------------------------------------------------
// Translation at record time (P1)
// -----------------------------------------------------------------------------

bool D3D11Manager::deferred_translate_enabled() const noexcept {
    return switches::d3d11::d3d11_deferred_translate.enabled() &&
           m_backend.supports_relocated_capture();
}

D3D11Manager::TranslatedListForTest D3D11Manager::translated_list_for_test(
    GuestAddr list) const {
    TranslatedListForTest out{};
    const CommandList* found = m_command_lists.find_live(list);
    if (found == nullptr || !found->recording) return out;
    out.draws = found->recording->translated_draws;
    out.runs = static_cast<u32>(found->recording->runs.size());
    out.spliced = found->recording->spliced;
    return out;
}

void D3D11Manager::note_recorded_call(DeferredRecording& recording,
                                      GuestAddr context,
                                      RecordedCallKind kind) {
    using Run = DeferredRecording::Run;
    if (!deferred_translate_enabled() || recording.calls.empty()) return;
    const u32 index = static_cast<u32>(recording.calls.size() - 1);
    // Translated runs are contiguous in the backend list: a new one starts
    // where the last ended (a draw that failed rolled its ops back).
    u32 next_op = 0;
    for (auto it = recording.runs.rbegin(); it != recording.runs.rend(); ++it) {
        if (it->kind == Run::Kind::Translated) {
            next_op = it->op_end;
            break;
        }
    }
    const auto open = [&](Run::Kind run_kind, Run::Entry entry) -> Run& {
        Run run{};
        run.kind = run_kind;
        run.entry = entry;
        run.call_begin = index;
        run.call_end = index;
        run.op_begin = next_op;
        run.op_end = next_op;
        if (entry == Run::Entry::Snapshot) {
            // The deferred context's bindings now: every setter recorded so
            // far has run on them, this call not yet.
            const auto state = m_context_states.find(context);
            ContextBindings snapshot{};
            if (state != m_context_states.end()) {
                snapshot = static_cast<const ContextBindings&>(state->second);
            }
            hold_bindings(snapshot);
            run.snapshot = static_cast<u32>(recording.snapshots.size());
            recording.snapshots.push_back(std::move(snapshot));
        }
        recording.runs.push_back(run);
        return recording.runs.back();
    };
    Run* current = recording.runs.empty() ? nullptr : &recording.runs.back();
    switch (kind) {
    case RecordedCallKind::Setter:
        if (current == nullptr) {
            current = &open(Run::Kind::Replay, Run::Entry::Start);
        } else if (current->kind == Run::Kind::Replay &&
                   current->entry == Run::Entry::None) {
            // A run that starts from no particular bindings cannot replay
            // a setter: it is absorbed, like a translated run's setters,
            // into the bindings a later snapshot takes.
            current = &open(Run::Kind::Translated, Run::Entry::Start);
        }
        break;
    case RecordedCallKind::Translated:
        if (current == nullptr || current->kind != Run::Kind::Translated) {
            current = &open(Run::Kind::Translated, Run::Entry::Start);
        }
        ++current->draws;
        current->op_end = static_cast<u32>(
            recording.translated ? recording.translated->operation_count()
                                 : 0u);
        break;
    case RecordedCallKind::Independent:
        if (current == nullptr) {
            current = &open(Run::Kind::Replay, Run::Entry::Start);
        } else if (current->kind == Run::Kind::Translated) {
            current = &open(Run::Kind::Replay, Run::Entry::None);
        }
        break;
    case RecordedCallKind::Dependent:
        if (current == nullptr) {
            current = &open(Run::Kind::Replay, Run::Entry::Start);
        } else if (current->kind == Run::Kind::Translated ||
                   current->entry == Run::Entry::None) {
            current = &open(Run::Kind::Replay, Run::Entry::Snapshot);
        }
        break;
    }
    current->call_end = index + 1;
}

const char* D3D11Manager::deferred_draw_state_ineligible(
    const ContextState& state, bool indexed) const {
    // Every check reads the deferred context's own bindings and fields of
    // the records they name that are fixed at creation (descriptions,
    // binding layouts, the swap-chain owner).
    if (state.predicate != 0) return "predication";
    if (!state.counting_queries.empty() || state.occlusion_interval ||
        state.statistics_interval) {
        return "an occlusion or statistics query building in the list";
    }
    if (state.geometry_shader != 0 || state.hull_shader != 0 ||
        state.domain_shader != 0) {
        return "a geometry, hull or domain shader";
    }
    const u32 topology = state.primitive_topology;
    if (topology >= 10 && topology <= 13) return "an adjacency topology";
    if (topology >= 33) return "a patch-list topology";
    const auto bound = [](GuestAddr address) { return address != 0; };
    if (std::any_of(state.stream_out_targets.begin(),
                    state.stream_out_targets.end(), bound)) {
        return "stream output";
    }
    if (line_rasterization_mode(state) != 0) {
        return "a line rasterization mode drawn as quads";
    }
    // Shaders. A descriptor-table stage (P3a) reads every t# and b# its
    // shader declares through its table, whose buffer slots are relocated
    // like flat bindings; the checks below cover that whole reach.
    const VertexShader* const vs = m_vertex_shaders.find_live(state.vertex_shader);
    const PixelShader* const ps = m_pixel_shaders.find_live(state.pixel_shader);
    // A stage reads only the registers its shader declares (the binding
    // layout's high-water marks, flat or table): a view left bound past them
    // is never read by this draw, so it cannot make the draw ineligible.
    // Scanning every one of the 128 slots, with an object lookup per bound
    // view, was ~10% of deferred recording.
    const auto srv_reach = [](const auto* shader) -> u32 {
        if (shader == nullptr) return 0;
        return shader->binding_layout.srv_slots;
    };
    const auto cb_reach = [](const auto* shader) -> u32 {
        if (shader == nullptr) return 0;
        return shader->binding_layout.constant_buffer_slots;
    };
    if (const InputLayout* layout =
            m_input_layouts.find_live(state.input_layout);
        layout != nullptr && layout->vertex_pulling) {
        return "vertex pulling";
    }
    const auto tiled_buffer = [&](GuestAddr address) {
        if (address == 0) return false;
        const Buffer* buffer = m_buffers.find_live(address);
        return buffer != nullptr &&
               (buffer->tiled || buffer->tile_pool ||
                (buffer->desc.misc_flags & D3D11_RESOURCE_MISC_TILED) != 0);
    };
    // A texture whose backend object or storage may change under the
    // capture: a swap chain's buffer (ResizeBuffers replaces it), a DYNAMIC
    // one (WRITE_DISCARD renames it), a tiled one.
    const auto unstable_texture = [&](GuestAddr address) -> const char* {
        if (address == 0) return nullptr;
        const Texture2D* texture = m_textures.find_live(address);
        if (texture == nullptr) return nullptr;
        if (texture->swap_chain_owner != 0) return "a swap-chain buffer";
        const u32 usage = texture->volume ? texture->volume_desc.usage
                                          : texture->desc.usage;
        const u32 misc = texture->volume ? texture->volume_desc.misc_flags
                                         : texture->desc.misc_flags;
        if (usage == D3D11_USAGE_DYNAMIC) return "a DYNAMIC texture";
        if ((misc & D3D11_RESOURCE_MISC_TILED) != 0) return "a tiled resource";
        return nullptr;
    };
    for (const GuestAddr view_address : state.render_targets) {
        if (view_address == 0) continue;
        const RenderTargetView* view =
            m_render_target_views.find_live(view_address);
        if (view == nullptr) continue;
        if (view->buffer != 0) return "a buffer render target";
        if (const char* why = unstable_texture(view->texture)) return why;
    }
    if (state.depth_stencil_view != 0) {
        if (const DepthStencilView* view =
                m_depth_stencil_views.find_live(state.depth_stencil_view)) {
            if (const char* why = unstable_texture(view->texture)) return why;
        }
    }
    // Typed-buffer views (flat or in a table) are relocated: their alias is
    // rebuilt over the storage of the splice.
    const auto stage = [&](const d3d11::SrvSlots& srvs,
                           const auto& constant_buffers, u32 srv_slots,
                           u32 cb_slots) -> const char* {
        for (u32 slot = 0; slot < srv_slots && slot < srvs.size(); ++slot) {
            if (srvs[slot] == 0) continue;
            const ShaderResourceView* view =
                m_shader_resource_views.find_live(srvs[slot]);
            if (view == nullptr) continue;
            if (view->buffer != 0) {
                if (tiled_buffer(view->buffer)) return "a tiled resource";
                continue;
            }
            if (const char* why = unstable_texture(view->texture)) return why;
        }
        for (u32 slot = 0; slot < cb_slots && slot < constant_buffers.size();
             ++slot) {
            if (tiled_buffer(constant_buffers[slot])) return "a tiled resource";
        }
        return nullptr;
    };
    if (const char* why = stage(state.pixel_shader_resources,
                                state.pixel_constant_buffers, srv_reach(ps),
                                cb_reach(ps))) {
        return why;
    }
    if (const char* why = stage(state.vertex_shader_resources,
                                state.vertex_constant_buffers, srv_reach(vs),
                                cb_reach(vs))) {
        return why;
    }
    // Output-merger UAVs: their buffers and counters are relocated and the
    // draw's writes recorded at splice as an immediate draw's are. A
    // texture's storage is not renamed, unless it is one of these.
    for (const GuestAddr address : state.output_merger_unordered_access_views) {
        if (address == 0) continue;
        const UnorderedAccessView* view =
            m_unordered_access_views.find_live(address);
        if (view == nullptr) continue;
        if (view->buffer != 0) {
            if (tiled_buffer(view->buffer)) return "a tiled resource";
            continue;
        }
        if (const char* why = unstable_texture(view->texture)) return why;
    }
    for (const GuestAddr address : state.vertex_buffers) {
        if (tiled_buffer(address)) return "a tiled resource";
    }
    if (indexed && tiled_buffer(state.index_buffer)) return "a tiled resource";
    return nullptr;
}

bool D3D11Manager::translate_deferred_draw(DeferredContext& context,
                                           GuestAddr self,
                                           const RecordedCall& call) {
    DeferredRecording& recording = *context.recording;
    if (!deferred_translate_enabled() || recording.translate_stopped) {
        return false;
    }
    auto& census = TranslateCensus::instance();
    const auto reject = [&](const char* why) {
        census.rejected(why);
        return false;
    };
    const auto state = m_context_states.find(self);
    if (state == m_context_states.end()) return reject("no context state");
    // These gates can change without a recorded context call, so they are
    // always read, never memoized with the immutable state descriptions.
    if (d3d11_census::enabled ||
        m_pixel_history_armed.load(std::memory_order_relaxed) ||
        m_diag_draw_pairs_armed.load(std::memory_order_relaxed)) {
        return reject("a draw diagnostic is armed");
    }
    if (!context.recording_queries.empty()) {
        return reject("a counting query building in the recording context");
    }
    const bool indexed = call.slot == 12 || call.slot == 20 || call.slot == 39;
    if (!recording.eligibility_valid ||
        recording.eligibility_next_call != recording.calls.size() ||
        recording.eligibility_indexed != indexed) {
        recording.eligibility_refusal =
            deferred_draw_state_ineligible(state->second, indexed);
        recording.eligibility_indexed = indexed;
        recording.eligibility_valid = true;
    }
    // The caller appends this draw after translation returns. A setter,
    // upload, Begin/End, nested list or any other recorded operation changes
    // this count again and forces the state checks on the following draw.
    recording.eligibility_next_call = recording.calls.size() + 1;
    if (recording.eligibility_refusal != nullptr) {
        return reject(recording.eligibility_refusal);
    }
    // The argument buffer belongs to the individual call, not its bindings.
    if (call.slot == 39 || call.slot == 40) {
        const Buffer* args = m_buffers.find_live(static_cast<GuestAddr>(call.args[0]));
        if (args != nullptr &&
            (args->tiled || args->tile_pool ||
             (args->desc.misc_flags & D3D11_RESOURCE_MISC_TILED) != 0)) {
            return reject("a tiled resource");
        }
    }
    if (!recording.translated) {
        recording.translated = m_backend.create_command_list();
        if (!recording.translated) {
            recording.translate_stopped = true;
            return reject("no backend command list");
        }
        // Room for a list like this context's last: appending a draw then
        // never moves every op captured before it.
        recording.translated->reserve_relocated(context.last_translated_ops,
                                                context.last_translated_relocs);
        recording.texture_backend_gen = texture_backend_gen();
    }
    if (texture_backend_gen() != recording.texture_backend_gen) {
        // A texture's backend object was replaced while recording: draws
        // translated before name the old one, and the list replays whole.
        recording.translate_stopped = true;
        return reject("a texture backend changed while recording");
    }
    ::vitreo::graphics::BackendCommandList& list = *recording.translated;
    const bool repeat_draws = switches::d3d11::d3d11_repeat_capture.enabled();
    if (repeat_draws && recording.repeat_valid &&
        recording.repeat_next_call == recording.calls.size() &&
        recording.repeat_call.slot == call.slot &&
        recording.repeat_call.arg_count == call.arg_count &&
        recording.repeat_call.args == call.args &&
        list.repeat_relocated_draw(recording.repeat_begin, recording.repeat_end)) {
        recording.repeat_next_call = recording.calls.size() + 1;
        ++recording.translated_draws;
        census.translated();
        return true;
    }
    // A run of GPU-sourced draws: the same call on the same argument buffer,
    // its offset a constant step past the previous draw's, nothing recorded
    // in between (a GPU-driven renderer issues one per object slot). The
    // backend extends the canonical draw; each still executes, in order.
    if (repeat_draws && recording.repeat_valid &&
        (call.slot == 39 || call.slot == 40) &&
        recording.repeat_next_call == recording.calls.size() &&
        recording.repeat_call.slot == call.slot &&
        recording.repeat_call.args[0] == call.args[0]) {
        const u32 previous = static_cast<u32>(recording.repeat_call.args[1]);
        const u32 offset = static_cast<u32>(call.args[1]);
        const u32 stride = offset - previous;
        if (offset > previous && (stride % 4u) == 0 &&
            (recording.repeat_stride == 0 || recording.repeat_stride == stride) &&
            list.extend_relocated_indirect_draw(recording.repeat_begin,
                                                recording.repeat_end, stride)) {
            recording.repeat_stride = stride;
            recording.repeat_call.args[1] = call.args[1];
            recording.repeat_next_call = recording.calls.size() + 1;
            ++recording.translated_draws;
            census.translated();
            return true;
        }
    }
    const usize mark = list.operation_count();
    ImmediateScratch& scratch = scratch_for(self);
    scratch.translate_reject = nullptr;
    if (!list.begin_relocated_capture()) {
        return reject("the relocated capture could not begin");
    }
    scratch.translating = true;
    // The arguments as context_draw_method decodes them (x86: 32-bit stack
    // slots, as recorded).
    const auto u = [&](usize i) { return static_cast<u32>(call.args[i]); };
    switch (call.slot) {
    case 12:  // DrawIndexed(IndexCount, StartIndexLocation, BaseVertexLocation)
        execute_draw(self, true, u(0), u(1), static_cast<i32>(u(2)), 1, 0);
        break;
    case 13:  // Draw(VertexCount, StartVertexLocation)
        execute_draw(self, false, u(0), u(1), 0, 1, 0);
        break;
    case 20:  // DrawIndexedInstanced(Count, Instances, Start, Base, First)
        execute_draw(self, true, u(0), u(2), static_cast<i32>(u(3)), u(1),
                     u(4));
        break;
    case 21:  // DrawInstanced(Count, Instances, Start, First)
        execute_draw(self, false, u(0), u(2), 0, u(1), u(3));
        break;
    case 39:  // DrawIndexedInstancedIndirect(pArgs, Offset)
        execute_draw(self, true, 0, 0, 0, 1, 0,
                     static_cast<GuestAddr>(call.args[0]), u(1));
        break;
    case 40:  // DrawInstancedIndirect(pArgs, Offset)
        execute_draw(self, false, 0, 0, 0, 1, 0,
                     static_cast<GuestAddr>(call.args[0]), u(1));
        break;
    default:
        break;
    }
    scratch.translating = false;
    const char* failure = list.relocated_capture_failure();
    const usize draws = list.relocated_capture_draws();
    (void)list.end_capture();
    const char* why = scratch.translate_reject != nullptr ? scratch.translate_reject
                      : failure != nullptr               ? failure
                      : draws != 1 ? "the draw recorded no backend draw"
                      : texture_backend_gen() != recording.texture_backend_gen
                          ? "a texture backend changed during translation"
                          : nullptr;
    scratch.translate_reject = nullptr;
    if (why != nullptr) {
        (void)list.rollback(mark);
        return reject(why);
    }
    recording.repeat_call = call;
    recording.repeat_stride = 0;
    recording.repeat_next_call = recording.calls.size() + 1;
    recording.repeat_begin = mark;
    recording.repeat_end = list.operation_count();
    recording.repeat_valid = true;
    ++recording.translated_draws;
    census.translated();
    return true;
}

const char* D3D11Manager::translated_execute_refusal(
    GuestAddr context, const DeferredRecording& recording,
    const ContextState& outer) const {
    if (recording.translated_draws == 0 || !recording.translated) {
        return "";  // nothing translated: replayed, not a refusal
    }
    if (recording.spliced) return "executed before";
    if (!m_backend.can_splice_command_list()) {
        return "this thread captures a command list";
    }
    // Learn (ExecuteCommandList): queries begun on the executing context
    // count the list's draws -- which they do when the list replays.
    if (!outer.counting_queries.empty() || outer.occlusion_interval ||
        outer.statistics_interval) {
        return "a query is building on the executing context";
    }
    if (texture_backend_gen() != recording.texture_backend_gen) {
        return "a texture backend changed since recording";
    }
    // A D3D10 context state turns the immediate context's draws off.
    const auto interface = m_interfaces.find(context);
    if (interface != m_interfaces.end()) {
        const auto device = m_devices.find(interface->second.owner);
        if (device != m_devices.end() && device->second.d3d10_active) {
            return "a D3D10 device state is active";
        }
    }
    return nullptr;
}

void D3D11Manager::apply_entry_bindings(GuestAddr context,
                                        const ContextBindings& bindings) {
    // Taken before the old ones go: they may name the same objects.
    hold_bindings(bindings);
    ContextState previous{};
    {
        ContextState& live = m_context_states[context];
        static_cast<ContextBindings&>(previous) =
            std::move(static_cast<ContextBindings&>(live));
        static_cast<ContextBindings&>(live) = bindings;
        // These bindings did not publish the stage tables.
        live.descriptor_table_cache = {};
    }
    release_bindings(std::move(previous));
}

void D3D11Manager::execute_command_list(GuestAddr context,
                                        GuestAddr list_address,
                                        bool restore_state) {
    auto list = m_command_lists.find_live(list_address);
    const auto interface = m_interfaces.find(context);
    if (list == nullptr || !list->recording ||
        interface == m_interfaces.end() ||
        list->device_owner != interface->second.owner) {
        d3d11_diag("ID3D11DeviceContext::ExecuteCommandList 0x%llx is not a "
                   "live command list of this device",
                   static_cast<unsigned long long>(list_address));
        return;
    }
    if (!is_deferred_context(context)) {
        d3d11::capture::note_execute(context, list_address,
                                     restore_state ? 1u : 0u);
    }
    // The list must outlive its own replay (a replayed call may release the
    // last outside reference to it).
    (void)hold_object(list_address);
    DeferredRecording& recording = *list->recording;

    // Learn: "the immediate context state is cleared before and after a
    // command list is executed" unless RestoreContextState keeps it. The
    // context's caches and its open queries are not state: they go along.
    ContextState outer = std::move(m_context_states[context]);
    const char* const refusal =
        translated_execute_refusal(context, recording, outer);
    ContextState run{};
    run.pipelines = std::move(outer.pipelines);
    run.descriptor_tables = std::move(outer.descriptor_tables);
    // The replayed bindings are not the ones that published these tables.
    run.descriptor_table_cache = {};
    run.counting_queries = std::move(outer.counting_queries);
    run.occlusion_interval = std::move(outer.occlusion_interval);
    if (recording.initial) {
        static_cast<ContextBindings&>(run) = *recording.initial;
        hold_bindings(*recording.initial);
    }
    m_context_states[context] = std::move(run);
    if (!restore_state) release_bindings(std::move(outer));

    if (refusal == nullptr) {
        // P1: the translated runs splice their ops -- every buffer binding
        // resolved against the storage of this moment, in list order -- and
        // the rest replay as before, each from the bindings it needs.
        using Run = DeferredRecording::Run;
        recording.spliced = true;
        u64 runs_translated = 0;
        u64 runs_replayed = 0;
        for (const Run& r : recording.runs) {
            if (r.kind == Run::Kind::Translated) {
                ++runs_translated;
                if (r.op_end == r.op_begin) continue;
                if (!m_backend.splice_command_list(recording.translated.get(),
                                                   r.op_begin, r.op_end)) {
                    // translated_execute_refusal answered for this thread
                    // and this list; a refusal now is a backend defect.
                    std::fprintf(stderr,
                                 "[vitreo] d3d11!ExecuteCommandList: the "
                                 "backend refused to splice ops [%u, %u)\n",
                                 r.op_begin, r.op_end);
                    continue;
                }
                // The accounting execute_draw leaves to the splice.
                if (r.draws != 0) {
                    diagnostics::phase_mark(diagnostics::LoadPhase::FirstDraw);
                }
                for (u32 i = 0; i < r.draws; ++i) {
                    diagnostics::phase_note_draw();
                }
                note_immediate_gpu_work(context, r.draws);
                continue;
            }
            ++runs_replayed;
            if (r.entry == Run::Entry::Snapshot &&
                r.snapshot < recording.snapshots.size()) {
                apply_entry_bindings(context, recording.snapshots[r.snapshot]);
            }
            for (u32 i = r.call_begin;
                 i < r.call_end && i < recording.calls.size(); ++i) {
                replay_recorded(context, recording.calls[i],
                                recording.replay_frame);
            }
        }
        TranslateCensus::instance().spliced(runs_translated, runs_replayed);
    } else {
        if (refusal[0] != '\0') TranslateCensus::instance().replayed(refusal);
        static const bool profile_runs =
            switches::d3d11::d3d11_deferred_run_profile.enabled();
        const auto candidate_state = [&] {
            const auto found = m_context_states.find(context);
            if (found == m_context_states.end()) return false;
            const auto& state = found->second;
            const auto unbound = [](GuestAddr address) { return address == 0; };
            return state.predicate == 0 && state.counting_queries.empty() &&
                   !state.occlusion_interval && !state.statistics_interval &&
                   state.geometry_shader == 0 && state.hull_shader == 0 &&
                   state.domain_shader == 0 && state.vertex_shader != 0 &&
                   state.index_buffer != 0 &&
                   state.primitive_topology != 0 &&
                   state.primitive_topology <
                       D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
                   std::all_of(state.stream_out_targets.begin(),
                               state.stream_out_targets.end(), unbound) &&
                   std::all_of(
                       state.output_merger_unordered_access_views.begin(),
                       state.output_merger_unordered_access_views.end(),
                       unbound);
        };
        thread_local DeferredRunProfile run_profile;
        for (auto it = recording.calls.begin(); it != recording.calls.end();
             ++it) {
            const RecordedCall& call = *it;
            if (profile_runs && call.slot == 39) {  // DrawIndexedInstancedIndirect
                auto end = it + 1;
                while (end != recording.calls.end() && end->slot == 39) ++end;
                ++run_profile.slot39_runs;
                run_profile.slot39_calls += static_cast<u64>(end - it);
                const bool candidate = end - it > 1 && candidate_state();
                (void)replay_call(context, call, recording.replay_frame);
                ++it;
                const bool measure = candidate && candidate_state();
                const auto start =
                    measure ? DeferredRunProfile::Clock::now()
                            : DeferredRunProfile::Clock::time_point{};
                const auto tail_calls = static_cast<u64>(end - it);
                for (; it != end; ++it) {
                    (void)replay_call(context, *it, recording.replay_frame);
                }
                if (measure) {
                    run_profile.candidate_tail_wall +=
                        DeferredRunProfile::Clock::now() - start;
                    ++run_profile.candidate_runs;
                    run_profile.candidate_tail_calls += tail_calls;
                }
                --it;
                continue;
            }
            replay_recorded(context, call, recording.replay_frame);
        }
        if (profile_runs) run_profile.finish_list();
    }

    ContextState done = std::move(m_context_states[context]);
    ContextState after = restore_state ? std::move(outer) : ContextState{};
    after.pipelines = std::move(done.pipelines);
    after.descriptor_tables = std::move(done.descriptor_tables);
    // Tables just moved independently of whoever published them.
    after.descriptor_table_cache = {};
    after.counting_queries = std::move(done.counting_queries);
    after.occlusion_interval = std::move(done.occlusion_interval);
    m_context_states[context] = std::move(after);
    release_bindings(std::move(done));
    d3d11_diag("ID3D11DeviceContext::ExecuteCommandList 0x%llx: %zu calls, "
               "%s (restore=%d)",
               static_cast<unsigned long long>(list_address),
               recording.calls.size(),
               refusal == nullptr ? "translated runs spliced" : "replayed",
               restore_state ? 1 : 0);
    unhold_object(list_address);
}

void D3D11Manager::replay_mapped_upload(GuestAddr context,
                                        const RecordedCall& upload,
                                        GuestAddr frame) {
    // Map(WRITE_DISCARD) on the executing context, the block's bytes into
    // what it hands out, Unmap: the immediate context's own upload path,
    // renaming and all.
    const GuestAddr resource = static_cast<GuestAddr>(upload.args[0]);
    const u32 subresource = static_cast<u32>(upload.args[1]);
    const GuestAddr block = static_cast<GuestAddr>(upload.args[2]);
    const usize bytes = static_cast<usize>(upload.args[3]);
    const GuestAddr mapped = frame + kReplayMappedOffset;
    RecordedCall map{};
    map.slot = 14;
    map.arg_count = 5;
    map.args = {resource, subresource, D3D11_MAP_WRITE_DISCARD, 0, mapped};
    if (static_cast<u32>(replay_call(context, map, frame)) != d3d11::S_OK) {
        d3d11_diag("ExecuteCommandList: the recorded Map of 0x%llx could not "
                   "be replayed",
                   static_cast<unsigned long long>(resource));
        return;
    }
    GuestAddr destination = 0;
    if (m_is_64bit) {
        const auto value = m_memory.read_u64(mapped);
        if (value.is_ok()) destination = static_cast<GuestAddr>(value.value());
    } else {
        const auto value = m_memory.read_u32(mapped);
        if (value.is_ok()) destination = value.value();
    }
    if (destination != 0) {
        // The recording holds its private arena throughout replay. Map on
        // the immediate context returns separate storage. For contiguous
        // arena bytes, copy straight from that backing into the mapping.
        // Keep write_bytes for destination protection and write tracking.
        if (const u8* source = m_memory.host_ptr(block, bytes)) {
            (void)m_memory.write_bytes(destination, source, bytes);
        } else {
            // A protection split can hide a contiguous host pointer even
            // when the entire guest range is readable.
            std::vector<u8> data(bytes);
            if (m_memory.read_bytes(block, data.data(), bytes).is_ok()) {
                (void)m_memory.write_bytes(destination, data.data(), bytes);
            }
        }
    }
    RecordedCall unmap{};
    unmap.slot = 15;
    unmap.arg_count = 2;
    unmap.args = {resource, subresource};
    (void)replay_call(context, unmap, frame);
}

}  // namespace vitreo::winapi::d3d11
