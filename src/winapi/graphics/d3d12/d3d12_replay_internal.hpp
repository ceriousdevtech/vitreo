// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d12_replay_internal.hpp
/// @brief The ExecuteCommandLists replay shared by the d3d12_replay*.cpp
///        files: the replay constants, ReplayResources, ReplayState and
///        the Replayer class. The constants sit in an anonymous namespace. Replayer
///        members whose callers all live in one file keep internal
///        linkage, as they had in d3d12_replay.cpp. Include from those
///        files only. Split out of d3d12_replay.cpp as verbatim code
///        motion.

#include "winapi/graphics/common/dxgi_format_traits.hpp"
#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/graphics/d3d12/d3d12_sampler_record_cache.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"
#include "graphics/shaders/ia_cut_rewrite.hpp"

#include "vitreo/wait_trace.hpp"
#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline d3d12 {

/// Set on a parallel-replay worker (Frontend::execute_parallel) to the
/// flag that hands its ExecuteCommandLists back to the serial replay. A
/// worker's operations are captured, not submitted, so it cannot wait for
/// the GPU to finish the work before a readback: such a list is replayed
/// again serially, with every list of the call.
inline thread_local bool* t_parallel_replay_abort = nullptr;

/// backend.flush_completion() for replay: on a parallel worker, aborts the
/// parallel replay and returns nothing.
[[nodiscard]] inline std::shared_ptr<::vitreo::graphics::GpuCompletion>
replay_flush_completion(::vitreo::graphics::GraphicsBackendDevice& backend) {
    if (t_parallel_replay_abort != nullptr) {
        *t_parallel_replay_abort = true;
        return nullptr;
    }
    return backend.flush_completion();
}

/// backend.wait_idle() for replay: false on a parallel worker (aborted).
[[nodiscard]] inline bool replay_wait_idle(
    ::vitreo::graphics::GraphicsBackendDevice& backend) {
    if (t_parallel_replay_abort != nullptr) {
        *t_parallel_replay_abort = true;
        return false;
    }
    return backend.wait_idle();
}

namespace {

constexpr u64 CONSTANT_CHUNK_BYTES = 256u * 1024u;
constexpr u32 STAGE_VERTEX = 0;
constexpr u32 STAGE_PIXEL = 1;
constexpr u32 STAGE_COMPUTE = 2;
/// A mesh pipeline's amplification and mesh shaders (graphics root
/// arguments, D3D12_SHADER_VISIBILITY_AMPLIFICATION / _MESH).
constexpr u32 STAGE_AMPLIFICATION = 3;
constexpr u32 STAGE_MESH = 4;

/// Register class of descriptor set N.
constexpr u32 SET_CBV = 0;
constexpr u32 SET_SRV = 1;
constexpr u32 SET_SAMPLER = 2;
constexpr u32 SET_UAV = 3;

/// The cut value of a pipeline's IBStripCutValue (DISABLED: none).
[[nodiscard]] inline ::vitreo::graphics::IndexCut strip_cut_of(const GraphicsState& gs) {
    switch (gs.strip_cut) {
    case D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF: return {true, 0xFFFFu};
    case D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF: return {true, 0xFFFFFFFFu};
    default: return {};
    }
}

}  // namespace

/// The values ResolveQueryData writes for one statistics query, read once
/// the GPU work it counted has completed: the 14 counters of
/// D3D12_QUERY_DATA_PIPELINE_STATISTICS1 (the first 11 are
/// ..._PIPELINE_STATISTICS), or {NumPrimitivesWritten,
/// PrimitivesStorageNeeded} for SO_STATISTICS_STREAMn
/// (d3d12_replay_statistics.cpp).
void statistics_values(const StatisticsResult& result, std::array<u64, 14>& out);

/// Backend objects the replay keeps between lists.
struct ReplayResources {
    /// Descriptor tables per stage (VS, PS, CS) and set. The backend
    /// snapshots a table when a draw is recorded, so one table per stage and
    /// set is rewritten for every draw.
    std::array<std::array<std::unique_ptr<::vitreo::graphics::BackendDescriptorTable>, 4>,
               5>
        tables;
    /// What each stage's sampler table was last filled from. A draw whose
    /// sampler sources (the same records, statics and table), sampler heap
    /// generation and shader all match leaves the table as it is and reuses
    /// the sampler-state records: an unbounded or SM 6.6 sampler table is
    /// the whole 2048-sampler heap, and refilling it cost ~140 us a draw
    /// (measured, M4 Pro: 2000 dispatches of a 2048-sampler table took
    /// ~150 us each, a window-only control ~8 us).
    struct SamplerMemo {
        bool valid{false};
        const void* shader{nullptr};
        const ::vitreo::graphics::BackendDescriptorTable* table{nullptr};
        const void* heap{nullptr};
        u64 generation{0};
        std::vector<std::pair<u8, const void*>> sources;
        std::vector<u32> records;
        std::array<u32, 16> bias{};
        u32 bias_mask{0};
        u32 point_mip_mask{0};
        u32 nudge_mask{0};
        /// The records in a buffer of their own, bound again by a draw that
        /// matches instead of uploading them (2048 x 48 bytes a draw).
        std::shared_ptr<const ::vitreo::graphics::BackendBuffer> record_buffer;
        /// bind_stage's sampler_fast_key of the fill (0: none).
        u64 fast_key{0};
        /// The fill bound a (0,0,0,1) border, and what
        /// stage_reads_misplaced_alpha said for it: a draw whose views say
        /// otherwise binds that sampler differently.
        bool opaque_black{false};
        bool misplaced_alpha{false};
    };
    std::array<SamplerMemo, 5> sampler_memo;
    /// What bind_view last wrote to each SRV / UAV slot of each stage's
    /// table from a descriptor record, and what it returned. A draw whose
    /// record for the slot reads the same (the fields bind_view reads),
    /// bound the same way, into a slot that still holds what that bind left
    /// there (BackendDescriptorTable::slot_contents), skips bind_view: an
    /// engine copies each draw's descriptors into a new place in its online
    /// heap, but consecutive draws name mostly the same views.
    struct ViewMemo {
        const ::vitreo::graphics::BackendDescriptorTable* table{nullptr};
        Descriptor d{};
        u8 mode{0};
        bool bound{false};
        u32 words{0};
        u64 word{0};
        const void* owned{nullptr};
        const void* storage{nullptr};
        std::array<u32, 7> raw_words{};
    };
    /// [stage][0 SRV, 1 UAV][slot].
    std::array<std::array<std::vector<ViewMemo>, 2>, 5> view_memo;
    /// The view records a translation at Close bound slot by slot (tables of
    /// a shader without heap windows), copied out of one group of 64 heap
    /// slots. Learn (Root Signature Version 1.0 / DESCRIPTORS_VOLATILE) lets
    /// the application write them until it executes the list: a group written
    /// since is compared then, and the list replays when a copy is not what
    /// its slot holds (Frontend::submit_translated).
    struct RecordGroup {
        DescriptorSlotGroup* from{nullptr};
        GuestAddr heap{0};
        u64 serial{0};
        usize first{0};   ///< the group's first slot
        u32 writes{0};    ///< from->writes before the first copy
        u64 taken{0};     ///< slots copied
        std::array<Descriptor, DescriptorSlotGroup::kSlots> records;
    };
    std::vector<std::unique_ptr<RecordGroup>> record_groups;
    usize record_groups_used{0};
    std::unordered_map<const DescriptorSlotGroup*, RecordGroup*> record_group_of;
    /// Forget the copies, keeping their storage.
    void drop_record_groups() {
        record_groups_used = 0;
        record_group_of.clear();
    }
    SamplerRecordBufferCache sampler_record_buffers;
    /// Record buffers a memo replaced, kept until the recording generation
    /// that last read them is complete.
    std::vector<std::pair<std::shared_ptr<const ::vitreo::graphics::BackendBuffer>, u64>> retired_sampler_records;
    /// Root-constant upload ring: CPU-visible chunks, reused once the GPU
    /// has finished the recording generation that last read them.
    struct Chunk {
        std::unique_ptr<::vitreo::graphics::BackendHeap> heap;
        u64 used{0};
        u64 retire_generation{0};
    };
    Chunk current;
    std::vector<Chunk> retired;
    /// The cull index pass's output (Replayer::cull_index_scratch): GPU
    /// memory bump-allocated, a chunk reused once the generation that last
    /// wrote it is complete. Never rewound within a generation, so the
    /// index pass of one draw never overwrites what an earlier draw of the
    /// same render pass still reads.
    Chunk cull_index_current;
    std::vector<Chunk> cull_index_retired;
    /// Read by a vertex stream the input layout reads with nothing bound
    /// (Learn: a fetch past an unbound or short buffer returns 0).
    std::unique_ptr<::vitreo::graphics::BackendHeap> zeros;
    /// Scratch textures recorded work still reads, and the recording
    /// generation after which they are free.
    struct Scratch {
        std::unique_ptr<::vitreo::graphics::BackendTexture2D> texture;
        u64 generation{0};
    };
    std::vector<Scratch> scratch_textures;
    /// Upload heaps of large ResolveQueryData calls, kept until the GPU has
    /// run the copy out of them.
    struct ScratchHeap {
        std::shared_ptr<::vitreo::graphics::BackendHeap> heap;
        u64 generation{0};
    };
    std::vector<ScratchHeap> scratch_heaps;
    /// A SUSPENDING_PASS whose RESUMING_PASS has not run yet in this
    /// ExecuteCommandLists. The copies are the local render-target state.
    struct SuspendedPass {
        bool active{false};
        bool allow_uav{false};
        std::vector<cmd::RenderPassSurface> surfaces;
        struct Local {
            std::unique_ptr<::vitreo::graphics::BackendTexture2D> copy;
            cmd::RenderPassSurface surface{};
            /// Texture3D surface: the bound mip's W window, in its own
            /// volume. `copy` stays empty.
            std::unique_ptr<::vitreo::graphics::BackendTexture3D> volume;
        };
        std::vector<Local> locals;
    };
    SuspendedPass suspended;
    /// Backend-only GPU memory recorded work still uses (a deserialized
    /// acceleration structure's build scratch), free after `generation`.
    struct Transient {
        std::unique_ptr<::vitreo::graphics::BackendHeap> heap;
        u64 generation{0};
    };
    std::vector<Transient> transient_heaps;
    /// The heap window a draw binds when no shader-visible heap supplies
    /// its range: the sentinel null slot alone.
    HeapWindowMirror null_window;
};

/// What Close-time translations gave back, in that order, each with the last
/// generation its operations were submitted into (0: never submitted), which
/// the GPU may still be reading it for.
template <typename T>
class ReturnedByGeneration {
public:
    /// An entry nothing took for this many generations was for a busier time.
    static constexpr u64 kIdleGenerations = 512;

    void give(T value, u64 generation) {
        m_newest = std::max(m_newest, generation);
        m_kept.push_back({std::move(value), generation, m_newest});
    }
    /// The free entry given back last of those @p fits accepts, so that the
    /// others age. What aged goes to @p surplus, for the caller to destroy
    /// without the lock.
    template <typename Fits>
    [[nodiscard]] std::optional<T> take(::vitreo::graphics::GraphicsBackendDevice& backend,
                                        const Fits& fits, std::vector<T>& surplus) {
        u64 complete = 0;
        const auto free = [&](const Kept& kept) {
            if (kept.generation <= complete) return true;
            if (!backend.generation_complete(kept.generation)) return false;
            complete = kept.generation;
            return true;
        };
        std::optional<T> taken;
        for (usize i = m_kept.size(); i-- > 0;) {
            if (!free(m_kept[i]) || !fits(m_kept[i].value)) continue;
            taken = std::move(m_kept[i].value);
            m_kept.erase(m_kept.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
        usize aged = 0;
        while (aged < m_kept.size() && m_kept[aged].since + kIdleGenerations < m_newest &&
               free(m_kept[aged])) {
            surplus.push_back(std::move(m_kept[aged++].value));
        }
        m_kept.erase(m_kept.begin(), m_kept.begin() + static_cast<std::ptrdiff_t>(aged));
        return taken;
    }

private:
    struct Kept {
        T value;
        u64 generation{0};
        /// m_newest at the time the entry was given back: its age is counted
        /// from there.
        u64 since{0};
    };
    std::vector<Kept> m_kept;
    u64 m_newest{0};
};

/// ReplayResources no Close-time translation holds, and apart from them the
/// chunks their lists needed beyond the first: the next list to take the same
/// ReplayResources may need none.
struct CloseTranslatePool {
    std::mutex mutex;
    ReturnedByGeneration<std::unique_ptr<ReplayResources>> idle;
    ReturnedByGeneration<ReplayResources::Chunk> uploads;
    ReturnedByGeneration<ReplayResources::Chunk> scratch;

    void give(std::unique_ptr<ReplayResources> resources, u64 generation);
    /// A free chunk of @p kept with exactly @p bytes; none has a null heap.
    [[nodiscard]] ReplayResources::Chunk take_chunk(
        ::vitreo::graphics::GraphicsBackendDevice& backend,
        ReturnedByGeneration<ReplayResources::Chunk>& kept, u64 bytes);
};

/// The access object of a pass or dispatch, to tell what its shaders reach.
struct ReachedBy {
    std::shared_ptr<::vitreo::graphics::GpuAccess> access;
    /// Serials of the render targets its pass writes whole: a subresource is
    /// in one state, so none of its draws reads them.
    std::shared_ptr<const std::vector<u64>> targets;
};

/// Slots of a view heap that an array of a shader can name
/// (Replayer::reach_run). Plain data, since a list notes thousands.
struct ReachedRun {
    DescriptorHeap* heap{nullptr};
    u64 first{0};
    u64 end{0};
    ArrayViews views{};
    u32 by{0};  ///< in CloseTranslation::reached_by
    /// The word in UPLOAD memory that bounds the slots further
    /// (HeapWindowUpperBound), 0: none.
    u64 bound_va{0};
    u32 bound_scale{0};
    u32 bound_add{0};
    u32 bound_least{0};
    /// The writes of the slots' group (DescriptorSlotGroup::writes) before a
    /// translation looked at them; empty: it did not.
    std::optional<u32> looked{};

    /// The end of the slots with @p value in the bounding word.
    [[nodiscard]] u64 end_for(u32 value) const {
        const u64 last = std::max<u64>(bound_least, u64{value} * bound_scale + bound_add);
        return std::min(end, first + last + 1u);
    }
};

/// A list translated into backend operations when it was closed
/// (Frontend::close_translate), and what ExecuteCommandLists checks before
/// it submits them instead of replaying the list.
struct CloseTranslation {
    /// What the translation's resources are retired against: no completion
    /// reaches it, so nothing they hold is reused while the translation can
    /// still be executed (Learn: a closed list may execute again, until
    /// Reset).
    static constexpr u64 kRetainGeneration = ~u64{0};
    /// A heap whose window the operations read in place: they bind @p table,
    /// so the window must still be that table when they are submitted.
    struct Window {
        GuestAddr heap{0};
        u64 serial{0};
        ::vitreo::graphics::BackendDescriptorTable* table{nullptr};
        ::vitreo::graphics::BackendBuffer* side{nullptr};
        HeapWindowRegions regions{};
        /// The slots the operations can read; in order and apart once the
        /// translation is done.
        std::vector<HeapWindowRange> reach{};
        /// Those that array texture declarations read. A write after Close
        /// ends what DescriptorHeap::reach_array_views said of them, so the
        /// submission says it again.
        std::vector<HeapWindowRange> array_reach{};
        /// Slots whose view a vertex program reads as a texture only
        /// (Replayer::vertex_record_fits), times 4 plus its class. With
        /// another view there at submission the list is replayed.
        std::vector<u32> textured{};
        void add_reach(u32 begin, u32 end) { add_range(reach, begin, end); }
        void add_array_reach(u32 begin, u32 end) { add_range(array_reach, begin, end); }
        void order_reach();

    private:
        static void add_range(std::vector<HeapWindowRange>& ranges, u32 begin, u32 end);
        static void order_ranges(std::vector<HeapWindowRange>& ranges);
    };
    /// A sampler heap the operations copied records of, and its write
    /// generation before the translation read any.
    struct SamplerHeap {
        GuestAddr heap{0};
        u64 serial{0};
        u64 generation{0};
        const DescriptorHeap* object{nullptr};
    };
    /// Slots of a view heap that a stage with an opaque black border reads,
    /// none of them misplacing the border's alpha when it was translated
    /// (Replayer::stage_reads_misplaced_alpha). Its samplers and pipeline are
    /// right for them only: with such a view there at submission the list is
    /// replayed. @p count 0: any slot of the heap.
    struct PlainAlpha {
        GuestAddr heap{0};
        u64 serial{0};
        u64 first{0};
        u64 count{0};
        [[nodiscard]] bool operator==(const PlainAlpha&) const = default;
    };
    /// What the list does to query heaps, in order, applied when it is
    /// submitted: the end of a timestamp query or, with no @p timestamp, of
    /// an occlusion query, or a ResolveQueryData into a READBACK buffer.
    struct QueryOp {
        enum class Kind : u8 { End, Resolve } kind{Kind::End};
        GuestAddr heap{0};
        u64 serial{0};
        u32 index{0};
        std::shared_ptr<::vitreo::graphics::GpuTimestamp> timestamp;
        std::shared_ptr<::vitreo::graphics::GpuOcclusionCounter> occlusion;
        cmd::ResolveQuery resolve{};
    };
    CloseTranslation() = default;
    CloseTranslation(const CloseTranslation&) = delete;
    CloseTranslation& operator=(const CloseTranslation&) = delete;
    /// Gives the resources back to the pool.
    ~CloseTranslation();

    std::unique_ptr<::vitreo::graphics::BackendCommandList> list;
    std::vector<Window> windows;
    std::vector<SamplerHeap> sampler_heaps;
    std::vector<PlainAlpha> plain_alpha;
    /// What its shaders reach through the heaps. The program may write those
    /// slots until it executes the list (Learn, DESCRIPTORS_VOLATILE).
    std::vector<ReachedRun> reach;
    std::vector<ReachedBy> reached_by;
    std::vector<QueryOp> query_ops;
    /// Every occlusion counter the operations count into.
    std::vector<std::shared_ptr<::vitreo::graphics::GpuOcclusionCounter>> occlusion_counters;
    /// READBACK buffers the operations write (Frontend::order_after_resolves).
    std::vector<std::pair<GuestAddr, u64>> readback_writes;
    /// The resolves of its lowered draws (Frontend::add_lowered_feedback),
    /// whose generation is known when it is submitted.
    std::vector<std::shared_ptr<::vitreo::graphics::BackendBuffer>> lowered_feedback;
    /// The Frontend::take_lowered_small blocks its lowered draws start from,
    /// given back once it is submitted.
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>> lowered_small;
    /// The operations use Frontend::translated_scratch, which only lists of
    /// normal queues share.
    bool shared_scratch{false};
    /// The operations write over what they started from: a list that runs
    /// again is replayed.
    bool once{false};
    std::unique_ptr<ReplayResources> resources;
    std::shared_ptr<CloseTranslatePool> pool;
    /// Nothing submits the operations again: what they use is free for other
    /// lists once the GPU has run them.
    void give_back_resources();
    /// The newest generation the operations were submitted into.
    std::atomic<u64> submitted{0};
    /// Frontend::run_translated: the first run took the operations, and what
    /// every later run submits (null with again_refused: replayed). Guarded
    /// by run_mutex, held through one run.
    std::mutex run_mutex;
    bool ran{false};
    bool again_refused{false};
    std::shared_ptr<CloseTranslation> again;
    /// Why the translation stopped (a frame-profile literal), or null.
    const char* refusal{nullptr};
    /// What the translation counted, added at each submission.
    ::vitreo::graphics::frame_profile::CounterRecord counters;
};

/// One closed list on its way through translation (Recording::translated).
struct CloseJob {
    enum class State : u8 { Queued, Running, Done };
    std::mutex mutex;
    diagnostics::wait_trace::Condition<std::condition_variable> done{
        diagnostics::wait_trace::Kind::D3d12Queue};
    State state{State::Queued};
    /// Null once Done: the list stays with replay.
    std::shared_ptr<CloseTranslation> result;
};

/// The state a list replays with.
struct ReplayState {
    PipelineState* pso{nullptr};
    /// Push member 14 of the vertex stage (graphics::kLayerStateOffset):
    /// kLayerLimitKnown | the bound views' slice count, and the view
    /// instance's RenderTargetArrayIndex added to a written index.
    u32 layer_limit{0};
    u32 layer_addend{0};
    /// SetPipelineState1's raytracing pipeline.
    GuestAddr state_object{0};
    u64 state_object_serial{0};
    /// ViewInstancingTier 3: the draw being replayed runs its views itself
    /// from PipelineState::vi_first on (Replayer::for_each_view is then
    /// called at that stage, not around the whole draw).
    bool vi_deferred{false};
    /// for_each_view's shader_layer for the deferred draw.
    bool vi_shader_layer{false};
    /// The view of a deferred draw being replayed (0 outside one).
    u32 vi_view{0};
    /// PIPELINE_STATISTICS counters the current work must not add to (the
    /// input assembler of views after the first: "For the stages that come
    /// before X, view instances do not increase those stages' pipeline
    /// statistics").
    u32 statistics_skip{0};
    /// 0 graphics, 1 compute.
    std::array<std::shared_ptr<const RootLayout>, 2> roots;
    std::array<DescriptorHeap*, 2> heaps{};
    struct RootArg {
        bool set{false};
        u64 table{0};
        u64 va{0};
        std::vector<u32> constants;
    };
    std::array<std::vector<RootArg>, 2> args;
    u32 topology{D3D_PRIMITIVE_TOPOLOGY_UNDEFINED};
    std::array<VertexBufferView, 32> vbs{};
    cmd::SetIndexBuffer ib{0, 0, 0};
    /// The memory each vertex buffer slot and the index buffer last resolved
    /// to (resolve_va_range): an engine draws many meshes from one pooled
    /// buffer, at a new offset each draw, and resolve_va's map walk ran for
    /// every stream of every draw.
    struct VaRangeMemo {
        Frontend::VaLookupMemo range;
        u64 retired{~u64{0}};
    };
    std::array<VaRangeMemo, 32> vb_memo{};
    VaRangeMemo ib_memo{};
    /// The render variant the last draw selected (Frontend::pipeline_variant):
    /// draws between pipeline changes repeat the same PSO and strides, and
    /// each one took the variant lock and hashed every stride. A PSO lives
    /// at least as long as the list that sets it (Learn), and a variant as
    /// long as its PSO.
    struct VariantMemo {
        const PipelineState* pso{nullptr};
        bool statistics{false};
        std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> strides{};
        ::vitreo::graphics::BackendPipeline* pipeline{nullptr};
    };
    VariantMemo variant_memo{};
    /// The output-merger part of the last draw's render pass description
    /// (Replayer::submit_draw), and the view fields it was built from: draws
    /// between OMSetRenderTargets calls rebuilt it, with a resource lookup
    /// per target, every draw. Resources outlive the list that binds them.
    struct PassTargetKey {
        GuestAddr resource{0};
        u64 serial{0};
        u32 format{0};
        u32 mip{0};
        u32 slice{0};
        u32 array_size{0};
        u32 flags{0};
        bool operator==(const PassTargetKey&) const = default;
    };
    struct PassMemo {
        bool valid{false};
        u32 count{0};
        bool has_dsv{false};
        std::array<PassTargetKey, 9> keys{};
        ::vitreo::graphics::BackendRenderPassDesc pass{};
        bool any_target{false};
        bool depth_read_only{false};
        bool stencil_read_only{false};
        /// What the draws since the last barrier reach, those that say so
        /// (Replayer::pass_access). Null before the first of them.
        std::shared_ptr<::vitreo::graphics::GpuAccess> access;
        /// ReachedBy::targets of the pass.
        std::shared_ptr<const std::vector<u64>> unread_targets;
    };
    PassMemo pass_memo{};
    std::vector<Viewport> viewports;
    std::vector<Rect> scissors;
    cmd::SetRenderTargets targets{};
    std::array<float, 4> blend_factor{1.0f, 1.0f, 1.0f, 1.0f};
    u32 stencil_ref{0};
    /// The occlusion query begun and not yet ended: every draw's samples
    /// count into it.
    std::shared_ptr<::vitreo::graphics::GpuOcclusionCounter> occlusion;
    /// PIPELINE_STATISTICS[1] and SO_STATISTICS_STREAMn queries begun and
    /// not yet ended in this list, and the GPU records of the interval the
    /// draws now add to (a Begin or End starts a new one, so a record is
    /// shared exactly by the queries open over all of it).
    struct OpenStatistics {
        GuestAddr heap{0};
        u32 index{0};
        std::shared_ptr<StatisticsResult> result;
    };
    std::vector<OpenStatistics> statistics;
    std::shared_ptr<::vitreo::graphics::BackendBuffer> statistics_interval;
    std::shared_ptr<::vitreo::graphics::BackendBuffer> so_interval;
    /// SetPredication's verdict: the predicated operations are skipped.
    bool predicated_off{false};
    /// A dispatch of this list has reached the backend. Before the first
    /// one an ordering barrier orders it after the lists before: those of
    /// one ExecuteCommandLists call meet at a boundary the queue records no
    /// barrier for (a dispatch ends any open pass anyway).
    bool dispatched{false};
    /// SetViewInstanceMask (default 0: every view disabled, for pipelines
    /// with D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING).
    u32 view_mask{0};
    /// Beginning clears of a matched RESUMING_PASS still in front of the
    /// replay cursor. The suspended pass already applied them.
    u32 skip_pass_clears{0};
};

/// resolve_va(@p va, 0, ...) through @p memo: a VA inside the memory the
/// memo last resolved, with no memory retired since (VAs are never reused),
/// is that memory at the same offset rule; anything else resolves and
/// refills the memo. Same answers as resolve_va (D3D12_VERTEX_BUFFER_VIEW /
/// D3D12_INDEX_BUFFER_VIEW BufferLocation: a GPU VA inside a buffer).
[[nodiscard]] inline bool resolve_va_range(Frontend& f, ReplayState::VaRangeMemo& memo,
                                           u64 va,
                                           ::vitreo::graphics::BackendBuffer*& buffer,
                                           u64& offset) {
    if (memo.retired == f.m_va_retired && memo.range.buffer != nullptr &&
        va >= memo.range.base && va - memo.range.base <= memo.range.max_start_offset) {
        buffer = memo.range.buffer;
        offset = va - memo.range.base;
        return true;
    }
    Frontend::VaLookupMemo fresh;
    if (!f.resolve_va(va, 0, buffer, offset, &fresh)) return false;
    if (fresh.buffer != nullptr) {
        memo.range = fresh;
        memo.retired = f.m_va_retired;
    }
    return true;
}

/// Frontend::pipeline_variant through @p st's memo: the same PSO, strides
/// and statistics choice as the last draw select the same pipeline.
[[nodiscard]] inline ::vitreo::graphics::BackendPipeline* pipeline_variant_memo(
    Frontend& f, ReplayState& st, PipelineState& pso,
    const std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides,
    bool statistics) {
    ReplayState::VariantMemo& memo = st.variant_memo;
    if (memo.pipeline != nullptr && memo.pso == &pso && memo.statistics == statistics &&
        memo.strides == strides) {
        return memo.pipeline;
    }
    ::vitreo::graphics::BackendPipeline* pipeline = f.pipeline_variant(pso, strides, statistics);
    memo.pso = &pso;
    memo.statistics = statistics;
    memo.strides = strides;
    memo.pipeline = pipeline;
    return pipeline;
}

class Replayer {
public:
    Replayer(Frontend& frontend, ReplayResources& resources)
        : f(frontend), rr(resources) {}
    /// A replay on a parallel-replay worker (Frontend::execute_parallel):
    /// its operations are captured into a list the submitter submits into
    /// recording generation @p generation, and other workers replay other
    /// lists of the same ExecuteCommandLists at the same time.
    Replayer(Frontend& frontend, ReplayResources& resources, u64 generation)
        : f(frontend), rr(resources), generation_(generation), parallel_(true) {}
    /// A translation at Close (Frontend::close_translate): captured as on a
    /// parallel worker, while other lists record, translate and replay.
    Replayer(Frontend& frontend, ReplayResources& resources, CloseTranslation& translation)
        : f(frontend), rr(resources), generation_(CloseTranslation::kRetainGeneration),
          parallel_(true), translation_(&translation) {}

    /// run() of a whole list, ordered against the lists around it.
    __attribute__((internal_linkage))
    void run_list(const Recording& recording, ReplayState& state, u64* early_flush_ns = nullptr);
    __attribute__((internal_linkage))
    void run(const CommandStore& commands, ReplayState& state,
             std::span<const ClosedComputeBindingPlan> compute_bindings = {},
             u64* early_flush_ns = nullptr);
    /// Resolve the dirty slots of @p heap's window that @p use reaches. False
    /// when the window is no longer the table @p use was translated against.
    bool sync_close_window(DescriptorHeap& heap, const CloseTranslation::Window& use);
    /// Look at the slots @p translation noted that the program wrote since
    /// it looked, or that it left for now.
    void reach_again(const CloseTranslation& translation);

private:
    Frontend& f;
    ReplayResources& rr;
    /// Nonzero on a parallel worker: the recording generation its captured
    /// operations land in. A capturing thread's backend reports generation
    /// 0, which no completion ever reaches.
    u64 generation_{0};
    bool parallel_{false};
    /// Set while translating at Close: what the operations depend on.
    CloseTranslation* translation_{nullptr};
    /// How far its lowered draws have used Frontend::translated_scratch.
    Frontend::TranslatedScratch scratch_{};
    /// Close-time translations sync heap windows on recording threads, so
    /// this replay syncs a heap under its window_replay_mutex too.
    const bool close_translate_{f.close_translating()};
    /// Set while a heap-window slot is resolved: a typed buffer view is held
    /// as raw memory (kTypedBufferRaw), so a shader that declares the slot
    /// ByteAddressBuffer / StructuredBuffer reads the view's bytes, and one
    /// that declares Buffer<T> decodes them (dxbc_to_spirv_typed_raw).
    bool raw_typed_buffers_{false};
    const bool memo_dirty_cbv_va_{switches::d3d12::d3d12_memo_dirty_cbv_va.enabled()};
    /// Read here, not at each draw: this one looks in the environment every time.
    const bool cull_in_draw_{switches::d3d12::d3d12_cull_in_draw.enabled()};
    const bool literal_table_window_reach_{
        switches::d3d12::d3d12_literal_table_window_reach.enabled()};
    const bool runtime_table_window_reach_{
        switches::d3d12::d3d12_runtime_table_window_reach.enabled()};
    enum class SrvLodTrace : u8 { Uncached, Pending, Off, On };
    SrvLodTrace srv_lod_trace_{
        switches::d3d12::d3d12_optimize_bind_view_routing.enabled()
            ? SrvLodTrace::Pending : SrvLodTrace::Uncached};

    [[nodiscard]] bool trace_srv_lod_enabled() {
        if (srv_lod_trace_ >= SrvLodTrace::Off) return srv_lod_trace_ == SrvLodTrace::On;
        // Latch at an existing trace check, not when a replay is created.
        const bool enabled = switches::d3d12::d3d12_trace_srv_lod.enabled();
        if (srv_lod_trace_ == SrvLodTrace::Pending) {
            srv_lod_trace_ = enabled ? SrvLodTrace::On : SrvLodTrace::Off;
        }
        return enabled;
    }

    /// The recording generation this replay's operations run in: what a
    /// resource they read is retired against.
    [[nodiscard]] u64 generation() const {
        return generation_ != 0 ? generation_ : f.m_backend.recording_generation();
    }

    struct BindingSource {
        enum class Kind : u8 { None, Record, View, Constants, Static, Direct, Translation } kind{};
        const Descriptor* record{nullptr};
        u64 va{0};
        u32 parameter{0};
        const SamplerState* sampler{nullptr};
    };
    // Replay-local capacity, shared sequentially by stage binds. Contents are
    // cleared on every call; no descriptor value is cached across draws.
    std::array<std::vector<BindingSource>, 4> m_binding_sources;
    /// The view record a descriptor table names at @p slot of @p heap. A
    /// translation at Close reads its own copy (ReplayResources::RecordGroup).
    [[nodiscard]] const Descriptor* table_record(DescriptorHeap& heap, u64 slot) {
        return translation_ != nullptr ? copied_record(heap, slot) : &heap.records[slot];
    }
    /// table_record, for the helpers outside this class.
    [[nodiscard]] auto table_records() {
        return [this](DescriptorHeap& heap, u64 slot) { return table_record(heap, slot); };
    }
    [[nodiscard]] const Descriptor* copied_record(DescriptorHeap& heap, u64 slot);
    /// The group copied_record used last: a table's records are neighbours.
    ReplayResources::RecordGroup* m_record_group{nullptr};
    /// bind_stage's per-stage side tables, the same way: cleared at the
    /// start of every bind, kept only for their capacity.
    struct StageScratch {
        std::vector<u32> sampler_records;
        std::vector<u32> srv_view_sizes;
        std::vector<u32> uav_view_sizes;
        std::vector<u32> cbv_limits;
        std::vector<u32> srv_null;
        std::vector<u32> uav_null;
        std::vector<u32> srv_typed_bias;
        std::vector<u32> uav_typed_bias;
    } m_stage_scratch;

    __attribute__((internal_linkage))
    ::vitreo::graphics::BackendDescriptorTable* table(u32 stage, u32 set, u32 slots,
                                            ::vitreo::graphics::BackendDescriptorClass klass);
    bool upload(const void* data, usize bytes, ::vitreo::graphics::BackendBuffer*& buffer,
                u64& offset, const u8** uploaded = nullptr,
                ::vitreo::graphics::frame_profile::Counter category =
                    ::vitreo::graphics::frame_profile::Counter::Count,
                u64 alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    bool upload_heap_window_params(std::span<const u32> params,
                                   ::vitreo::graphics::BackendBuffer*& buffer, u64& offset);
    enum class CbvPayload : u8 { SrvSize, UavSize, SrvNull, UavNull, SrvBias, UavBias, Limit, Count };
    bool upload_cbv_payload(u32 stage, std::span<const u32> words, CbvPayload payload,
                            ::vitreo::graphics::BackendBuffer*& buffer, u64& offset,
                            ::vitreo::graphics::frame_profile::Counter category);
    Resource* resource(GuestAddr address, u64 serial) {
        return f.find_serial<Resource>(address, serial, Kind::Resource);
    }
    /// Bind @p d; returns the view's size in 32-bit words for a raw or
    /// structured buffer view (the push block's size table), else 0.
    /// @p bound is true only when a real resource was written to the slot.
    __attribute__((internal_linkage))
    /// @p uint_view: the slot is a float typed UAV the shader declared as a
    /// uint image for its atomics (CompiledShader::uint_view_uavs); an
    /// R32_FLOAT view is bound as R32_UINT.
    /// @p buffer_view: the shader declared the slot raw or structured
    /// (CompiledShader::buffer_view_ranges); a typed buffer descriptor
    /// there is bound as its element bytes.
    /// @p array_view: the shader declared the slot as an array texture
    /// (CompiledShader::array_texture_slot): the view is made in that shape,
    /// and in the other one without it.
    u32 bind_view(::vitreo::graphics::BackendDescriptorTable& t, unsigned slot,
                  const Descriptor& d, bool uav, bool& bound,
                  bool uint_view = false, bool buffer_view = false, bool array_view = false,
                  Resource** resolved_resource = nullptr);
    /// bind_view for a stage table's record slot, skipped when the slot
    /// still holds what the same view last bound there
    /// (ReplayResources::view_memo).
    __attribute__((internal_linkage))
    u32 bind_view_memo(u32 stage, ::vitreo::graphics::BackendDescriptorTable& t,
                       unsigned slot, const Descriptor& d, bool uav, bool& bound,
                       bool uint_view, bool buffer_view, bool array_view);
    /// bind_view's phases, each called once, all in
    /// d3d12_replay_bindings.cpp: a buffer (or sampler feedback map) view,
    /// its typed-buffer form, and a 3D texture view.
    [[gnu::always_inline]] __attribute__((internal_linkage))
    u32 bind_view_buffer(::vitreo::graphics::BackendDescriptorTable& t, unsigned slot,
                         const Descriptor& d, bool uav, bool& bound,
                         Resource* r, u32 view_dxgi, bool buffer_view);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    u32 bind_view_typed_buffer(::vitreo::graphics::BackendDescriptorTable& t,
                               unsigned slot, const Descriptor& d, bool uav,
                               bool& bound, Resource* r,
                               ::vitreo::graphics::BackendBuffer* buffer, u32 view_dxgi);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    u32 bind_view_texture3d(::vitreo::graphics::BackendDescriptorTable& t, unsigned slot,
                            const Descriptor& d, bool uav, bool& bound,
                            Resource* r, u32 view_dxgi, u16 mapping,
                            ::vitreo::graphics::PixelFormat view_format);
    /// Read the already published mirror under replay ownership.
    HeapWindowMirror* clean_heap_window(DescriptorHeap& heap, const HeapWindowRegions& regions);
    /// @p heap's window mirror (rr.null_window for a null heap), made on
    /// first use, with dirty slots in @p ranges and from @p suffix_begin
    /// onward resolved (all when @p full). A suffix starting at count is empty.
    /// @p residue_suffixes optionally widens that union per absolute slot mod 4.
    /// Null when the backend cannot make it.
    /// @p regions: those the shader reads.
    __attribute__((internal_linkage))
    HeapWindowMirror* sync_heap_window(DescriptorHeap* heap, const HeapWindowRegions& regions,
                                       bool full, u32 suffix_begin,
                                       std::span<const HeapWindowRange> ranges,
                                       const std::array<u32, 4>* residue_suffixes,
                                       ::vitreo::graphics::frame_profile::Counter profile_reason);
    /// Append @p d's buffer residency record (graphics::kTiledResidency*)
    /// to @p words and return its word offset; 0 for a view of a resource
    /// that is not a tiled buffer.
    __attribute__((internal_linkage))
    u32 append_buffer_residency(const Descriptor& d, std::vector<u32>& words);
    /// The window's buffer residency records, by id, for @p heap (null: no
    /// records), into @p words.
    __attribute__((internal_linkage))
    void window_residency_words(DescriptorHeap* heap, HeapWindowMirror& window,
                                std::vector<u32>& words);
    /// Write slot @p slot of @p window from @p d.
    __attribute__((internal_linkage))
    void resolve_heap_window_slot(HeapWindowMirror& window, u32 slot,
                                  const Descriptor* d, bool array_read, bool compact,
                                  Frontend::VaLookupMemo* cbv_memo);
    __attribute__((internal_linkage))
    void finish_heap_window_slot(HeapWindowMirror& window, u32 slot,
                                 const Descriptor* d, bool array_read, u32 entry, bool bound,
                                 Resource* const* resolved_resource = nullptr);
    /// The slot's view in the array region (HeapWindowRegions::array_views).
    /// @p array_read: an array declaration reads the record
    /// (DescriptorSlotGroup::array_read).
    __attribute__((internal_linkage))
    void resolve_window_array_view(HeapWindowMirror& window, u32 slot, const Descriptor& d,
                                   bool array_read);
    /// Tell the heap which slots the stage's array texture declarations read,
    /// from its segments' @p bases.
    __attribute__((internal_linkage))
    void reach_array_views(const CompiledShader& shader, DescriptorHeap& heap,
                           std::span<const u64> bases);
    /// Give the typed SRV just bound to @p slot as raw memory its texture
    /// buffer too: the entry bits that say so
    /// (graphics::kTypedBufferTextureFloat and its kin, and the bias), or 0
    /// when the view gets none.
    __attribute__((internal_linkage))
    u32 install_window_typed_texture(HeapWindowMirror& window, u32 slot,
                                     const Descriptor& d, Resource* r);
    /// Words 1-7 of the last typed view bind_view bound as raw memory
    /// (graphics::kTypedBufferRaw in its returned entry).
    std::array<u32, 7> m_typed_raw_words{};
    struct WindowSnapshotEntry {
        u32 slot;
        bool repeated;
        /// DescriptorSlotGroup::array_read of the slot.
        bool array_read;
        Descriptor record;
    };
    /// A sync's slots to resolve, then copies of their records.
    struct WindowSelection {
        u32 slot;
        bool repeated;
    };
    std::vector<WindowSelection> m_window_selected;
    std::vector<WindowSnapshotEntry> m_window_snapshot;
    std::vector<::vitreo::graphics::BackendPreparedTextureView> m_window_prepared;
    std::vector<HeapWindowRange> m_window_ranges;
    /// reach_array_views: the slots it named for the stage being bound.
    std::vector<HeapWindowRange> m_window_array_ranges;
    /// The side buffer of the window the vertex stage bound last.
    ::vitreo::graphics::BackendBuffer* m_window_side{nullptr};
    /// vertex_record_fits: the heap slot of each view of the draw's record.
    std::vector<u32> m_record_slots;
    /// Borrowed immutable slices from rr.current for this list replay.
    /// A Metal flush cannot recycle the active chunk. reserve() clears the
    /// slices before retiring that chunk against the recording generation.
    struct UploadMemo {
        std::span<const u8> bytes;
        ::vitreo::graphics::BackendBuffer* buffer{nullptr};
        u64 offset{0};
    };
    std::array<UploadMemo, 2> m_window_param_uploads{};
    std::array<std::array<UploadMemo, static_cast<usize>(CbvPayload::Count)>,
               STAGE_COMPUTE + 1> m_cbv_payload_uploads{};
    unsigned m_window_param_recent{0};
    /// bind_stage_heap_window's, kept so that a bind allocates nothing.
    std::vector<u64> m_window_bases;
    std::vector<u32> m_window_params;
    /// draw_view's push blocks, taken for a draw and given back after it: a
    /// draw made within another finds none and allocates its own.
    std::array<std::vector<u32>, 2> m_draw_push;
    std::vector<u32> m_closed_compute_push;
    bool m_time_dispatch_uploads{false};

    bool bind_stage(ReplayState& st, u32 stage, const CompiledShader& shader,
                    std::array<const ::vitreo::graphics::BackendDescriptorTable*,
                               ::vitreo::graphics::BACKEND_MAX_DESCRIPTOR_SETS>& out,
                    std::vector<u32>& push,
                    const ClosedComputeBindingPlan* compute_bindings = nullptr,
                    bool reuse_draw_payloads = false);
    /// The stage's gathered sources, or its heap window, reach a texture view
    /// whose alpha Metal's border colour misses (d3d_border_alpha_misplaced).
    [[nodiscard]] bool stage_reads_misplaced_alpha(
        ReplayState& st, u32 stage, const CompiledShader& shader,
        const RootLayout& root, const std::vector<ReplayState::RootArg>& args);
    /// Calls @p visit(first slot, slot count) -> bool (true stops) for what
    /// the stage's heap window can read of st.heaps[0], count 0 for any slot.
    template <typename Visit>
    bool visit_window_reach(ReplayState& st, u32 stage, const CompiledShader& shader,
                            const RootLayout& root,
                            const std::vector<ReplayState::RootArg>& args, Visit&& visit);
    /// The translation holds only while stage_reads_misplaced_alpha stays
    /// false for this stage (CloseTranslation::plain_alpha).
    void note_plain_alpha(ReplayState& st, u32 stage, const CompiledShader& shader,
                          const RootLayout& root,
                          const std::vector<ReplayState::RootArg>& args);
    /// bind_stage's phases, each called once from bind_stage (or from the
    /// phase above it), all in d3d12_replay_bindings.cpp.
    struct BindStageState;
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void bind_stage_sampler_fast_key(
        ReplayState& st, u32 stage, const CompiledShader& shader,
        const RootLayout* root, const std::vector<ReplayState::RootArg>& args,
        const std::array<u32, 4>& slots, u64& sampler_fast_key,
        bool& sampler_fast_hit);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void bind_stage_gather_root(u32 stage, const CompiledShader& shader,
                                const RootLayout* root,
                                const std::vector<ReplayState::RootArg>& args,
                                const std::array<u32, 4>& slots,
                                bool sampler_fast_hit);
    void bind_stage_gather_closed_compute(const ClosedComputeBindingPlan& plan,
                                         const std::vector<ReplayState::RootArg>& args,
                                         bool sampler_fast_hit);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void bind_stage_gather_reserved(ReplayState& st, u32 stage,
                                    const CompiledShader& shader,
                                    const RootLayout* root,
                                    const std::array<u32, 4>& slots,
                                    bool sampler_fast_hit);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    bool bind_stage_sampler_memo(
        BindStageState& s, u32 set, ReplayResources::SamplerMemo* memo,
        ::vitreo::graphics::BackendDescriptorTable* t,
        std::vector<std::pair<u8, const void*>>& sampler_key);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void bind_stage_slot(BindStageState& s, u32 set, u32 slot,
                         ::vitreo::graphics::BackendDescriptorTable* t);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void bind_stage_record_slot(BindStageState& s, u32 set, u32 slot,
                                ::vitreo::graphics::BackendDescriptorTable* t,
                                const BindingSource& src);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    bool bind_stage_sampler_records(BindStageState& s);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    bool bind_stage_view_sizes(BindStageState& s);
    /// The slot @p segment of a stage's heap window starts at in @p heap; ~0
    /// when the stage cannot see its table (unless @p visible is known), or
    /// that is unset or in another heap. A null @p heap becomes the table's.
    [[nodiscard]] u64 window_segment_base(const CompiledShader::HeapWindow::Segment& segment,
                                          const RootLayout& root, u32 stage,
                                          const std::vector<ReplayState::RootArg>& args,
                                          DescriptorHeap*& heap, bool visible);
    __attribute__((internal_linkage))
    bool bind_stage_heap_window(BindStageState& s,
                                const ClosedComputeBindingPlan* compute_bindings);
    __attribute__((internal_linkage))
    bool bind_stage_tiled_sources(u32 stage, const CompiledShader& shader,
                                  const std::array<u32, 4>& slots);
    /// What each real slot of a tiled-status shader is bound to (null / 0
    /// when nothing): a table descriptor, or a root descriptor's GPU VA.
    struct TiledStatusSources {
        std::vector<const Descriptor*> srv;
        std::vector<u64> srv_va;
        std::vector<const Descriptor*> uav;
        std::vector<u64> uav_va;
        std::vector<const SamplerState*> samplers;
    };
    /// Tiled resources tier 2 (CompiledShader::tiled_status): residency
    /// companions, status twins and buffer residency records, after the
    /// stage's tables are bound.
    bool bind_tiled_status(u32 stage, const CompiledShader& shader,
                           const TiledStatusSources& in);
    /// @p indirect: the counts come from that GPU buffer (ExecuteIndirect).
    void draw(ReplayState& st, bool indexed, const cmd::DrawIndexed& d,
              const ::vitreo::graphics::BackendIndirectArgs* indirect = nullptr);
    /// Runs @p one once per enabled view instance of st.pso (once when view
    /// instancing is off) with that view's pipeline, viewports, scissors
    /// and render targets in @p st; restores them after. @p shader_layer:
    /// the translated stage applies the render-target array index location
    /// itself (push member 14) instead of the views being re-sliced.
    void for_each_view(ReplayState& st, bool shader_layer,
                       const std::function<void()>& one);
    /// One view instance of draw (the whole draw when view instancing is
    /// off).
    void draw_view(ReplayState& st, bool indexed, const cmd::DrawIndexed& d,
                   const ::vitreo::graphics::BackendIndirectArgs* indirect);
    /// IBStripCutValue on an indexed draw that Metal draws itself: when the
    /// index data may hold a value Metal's restart treats differently
    /// (ia_cut_rewrite.hpp), @p call draws a rewritten 32-bit stream that
    /// @p kept owns. False: nothing to draw, or the rewrite failed loudly.
    bool apply_strip_cut(
        ReplayState& st, const cmd::DrawIndexed& counts,
        const ::vitreo::graphics::BackendIndirectArgs* indirect,
        ::vitreo::graphics::BackendDrawCall& call,
        std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& kept);
    /// Raster state, render pass and draw of a call whose pipeline and
    /// vertex bindings are already filled. True when the draw was recorded.
    /// @p access: all that its vertex stage reads and its shaders write, null
    /// when that is not known.
    bool submit_draw(ReplayState& st, ::vitreo::graphics::BackendDrawCall& call,
                     std::shared_ptr<const ::vitreo::graphics::GpuAccess> access = nullptr);
    /// @p st.pass_memo for the render targets bound now.
    void update_pass_memo(ReplayState& st);

    // What the work being recorded reaches of the memory the GPU writes
    // (graphics::GpuAccess, d3d12_replay_access.cpp).
    [[nodiscard]] std::shared_ptr<::vitreo::graphics::GpuAccess> new_access();
    /// While one lives, bind_stage tells @p access what it binds: all that a
    /// vertex stage can read, and all that any other stage can write. Null:
    /// the work that is bound is not known.
    class NoteReach {
    public:
        NoteReach(Replayer& replayer, std::shared_ptr<::vitreo::graphics::GpuAccess> access,
                  std::shared_ptr<const std::vector<u64>> targets = nullptr);
        ~NoteReach();
        NoteReach(const NoteReach&) = delete;
        NoteReach& operator=(const NoteReach&) = delete;

    private:
        Replayer& m_replayer;
        std::shared_ptr<::vitreo::graphics::GpuAccess> m_access;
        std::shared_ptr<const std::vector<u64>> m_targets;
    };
    /// Tell the access object that the draws of @p st's pass share of its
    /// targets, and return it.
    [[nodiscard]] const std::shared_ptr<::vitreo::graphics::GpuAccess>& pass_access(ReplayState& st);
    /// Vertex and index buffers of a draw, and its indirect arguments.
    void reach_input(const ReplayState& st, bool indexed, bool indirect);
    /// While one lives, the clears and copies recorded write only @p written.
    class WritesOnly {
    public:
        explicit WritesOnly(const Resource* written);

    private:
        std::optional<::vitreo::graphics::GpuAccessScope> m_scope;
    };
    void reach_anything(bool writes, const char* why);
    void reach_marks(std::span<::vitreo::graphics::GpuWriteMark* const> marks, bool writes);
    void reach_va(u64 va, bool writes);
    void reach_view(const Descriptor& view, const ArrayViews& as);
    /// What the tables and root descriptors of the stage bound last reach.
    void reach_sources(u32 stage, const CompiledShader& shader);
    /// What it reaches in the heap: segment k from slot @p bases[k] on.
    void reach_window(const BindStageState& s, DescriptorHeap& heap, std::span<const u64> bases);
    void reach_run(ReachedRun run);
    void reach_slots(const ReachedRun& run);
    /// The constant that bounds the offsets into a wide segment: its value, or
    /// where in UPLOAD memory it is.
    struct WindowBound {
        u64 va{0};
        u32 value{0};
    };
    [[nodiscard]] std::optional<WindowBound> window_bound(
        const BindStageState& s, const ::vitreo::graphics::HeapWindowUpperBound& bound) const;
    std::shared_ptr<::vitreo::graphics::GpuAccess> reach_;
    std::shared_ptr<const std::vector<u64>> reach_targets_;
    /// The object told last, and how many there were so far: the lists below
    /// say what that one was told already.
    const ::vitreo::graphics::GpuAccess* reach_last_{nullptr};
    u64 reach_serial_{0};
    u32 reach_views_{0};  ///< views looked at for it
    struct ReachedVa {
        u64 begin{0};
        u64 end{0};
        u64 serial{0};  ///< ~0: the GPU does not write there
    };
    std::array<ReachedVa, 64> reached_vas_{};
    std::array<std::pair<u64, u64>, 64> reached_resources_{};  ///< by serial, with direction
    struct ReachedSlots {
        u64 serial{0};
        const DescriptorHeap* heap{nullptr};
        u64 first{0};
        u64 end{0};
        ArrayViews views{};
    };
    /// A draw's own tables, by their first slot, and the last long arrays,
    /// which many draws share.
    std::array<ReachedSlots, 32> reached_tables_{};
    std::array<ReachedSlots, 2> reached_arrays_{};
    u32 reached_arrays_next_{0};
    /// The marks of the arguments ExecuteIndirect draws from; not set: they
    /// are not known.
    std::optional<std::span<::vitreo::graphics::GpuWriteMark* const>> indirect_marks_;
    /// A pipeline whose geometry, hull or domain stage was lowered.
    /// A geometry or tessellation draw. @p indirect set: its counts are in
    /// a GPU buffer and the CPU never reads them (assemble_on_gpu).
    void draw_lowered(ReplayState& st, bool indexed, const cmd::DrawIndexed& d,
                      const ::vitreo::graphics::BackendIndirectArgs* indirect = nullptr);
    // Phases of draw_view and draw_lowered, and the lambdas they shared
    // (d3d12_replay_draw.cpp).
    __attribute__((internal_linkage))
    bool view_read_indirect_counts(bool indexed,
                                   const ::vitreo::graphics::BackendIndirectArgs*& indirect,
                                   cmd::DrawIndexed& counts);
    __attribute__((internal_linkage))
    bool view_draw_gpu_assembled(ReplayState& st, bool indexed, PipelineState* pso,
                                 const cmd::DrawIndexed& counts,
                                 const ::vitreo::graphics::BackendIndirectArgs* indirect);
    __attribute__((internal_linkage))
    bool view_stream_vertex_output(ReplayState& st, bool indexed, PipelineState* pso,
                                   const cmd::DrawIndexed& draw);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    bool view_publish_flat_cbv(
        u32 stage, const CompiledShader& shader,
        std::array<const ::vitreo::graphics::BackendBuffer*,
                   ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS>& buffers,
        std::array<u64, ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS>& offsets,
        std::array<const ::vitreo::graphics::BackendDescriptorTable*,
                   ::vitreo::graphics::BACKEND_MAX_DESCRIPTOR_SETS>& tables,
        std::vector<u32>& push);
    struct LoweredDraw;
    /// The Frontend::take_lowered_small blocks of a draw. They go back when
    /// this does: nothing recorded later names them.
    class LoweredSmallBlocks {
    public:
        LoweredSmallBlocks() = default;
        LoweredSmallBlocks(LoweredSmallBlocks&&) = default;
        LoweredSmallBlocks& operator=(LoweredSmallBlocks&& other) {
            std::swap(m_frontend, other.m_frontend);
            m_blocks.swap(other.m_blocks);
            return *this;
        }
        ~LoweredSmallBlocks() {
            if (!m_blocks.empty()) m_frontend->return_lowered_small(m_blocks);
        }
        ::vitreo::graphics::BackendBuffer* keep(
            Frontend& frontend, std::unique_ptr<::vitreo::graphics::BackendBuffer> block) {
            m_frontend = &frontend;
            return m_blocks.emplace_back(std::move(block)).get();
        }

    private:
        Frontend* m_frontend{nullptr};
        std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>> m_blocks;
    };
    /// What a geometry kernel wrote, read by lowered_geometry_raster.
    struct GeometryExpansion {
        ::vitreo::graphics::BackendBuffer* expanded{nullptr};
        ::vitreo::graphics::BackendBuffer* counter{nullptr};
        u64 invocations{0};
        /// False: the rasterizer gets no stream of it.
        bool rasterize{false};
    };
    /// One lowered_tessellate run: what its kernels hand on, and the
    /// tessellator's output, read by lowered_domain and lowered_tess_raster.
    struct LoweredTess {
        u32 point_capacity{0};
        u32 index_capacity{0};
        u32 out_vertices{0};
        u32 ds_vec4s{0};
        ::vitreo::graphics::BackendBuffer* cp_out{nullptr};
        ::vitreo::graphics::BackendBuffer* pc_out{nullptr};
        ::vitreo::graphics::BackendBuffer* points{nullptr};
        ::vitreo::graphics::BackendBuffer* connectivity{nullptr};
        ::vitreo::graphics::BackendBuffer* domain_records{nullptr};
        ::vitreo::graphics::BackendBuffer* block{nullptr};
        ::vitreo::graphics::BackendBuffer* args{nullptr};
        /// Where each starts in its buffer (Frontend::lowered_scratch; 0 in
        /// one of its own).
        u64 cp_offset{0};
        u64 pc_offset{0};
        u64 points_offset{0};
        u64 connectivity_offset{0};
        u64 domain_offset{0};
        /// Read by the steps before the domain kernel only.
        ::vitreo::graphics::BackendComputePipeline* hull{nullptr};
        ::vitreo::graphics::BackendComputePipeline* patch{nullptr};
        ::vitreo::graphics::BackendComputePipeline* scan{nullptr};
        ::vitreo::graphics::BackendBuffer* hull_words{nullptr};
        ::vitreo::graphics::BackendBuffer* factors{nullptr};
        ::vitreo::graphics::BackendBuffer* counts{nullptr};
        u64 factors_offset{0};
        u64 counts_offset{0};
    };
    template <typename Body>
    bool lowered_at_stage(LoweredDraw& s, u32 stage, const Body& body);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    bool lowered_input_topology(LoweredDraw& s);
    /// Assemble a draw without an index buffer on the CPU and capture its
    /// vertices; false: it is too large, assemble_on_gpu takes it.
    bool assemble_known(LoweredDraw& s);
    __attribute__((internal_linkage))
    void lowered_note_uncounted_pixels(LoweredDraw& s);
    /// Frontend::take_lowered_small for a draw: given back when the draw is
    /// recorded.
    __attribute__((internal_linkage))
    ::vitreo::graphics::BackendBuffer* lowered_make_small(LoweredDraw& s, const void* data,
                                                        usize bytes);
    __attribute__((internal_linkage))
    ::vitreo::graphics::BackendBuffer* lowered_make(LoweredDraw& s, u64 bytes, const void* data,
                                          bool index);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    bool lowered_assemble_cpu(LoweredDraw& s);
    __attribute__((internal_linkage))
    bool lowered_bind_cbs(ReplayState& st, ::vitreo::graphics::BackendDispatchCall& call,
                          u32 visibility, const CompiledShader& shader,
                          std::vector<u32>& push);
    __attribute__((internal_linkage))
    bool lowered_attach_counters(ReplayState& st, ::vitreo::graphics::BackendDispatchCall& call,
                                 u32 visibility, const CompiledShader& shader);
    __attribute__((internal_linkage))
    ::vitreo::graphics::BackendComputePipeline* lowered_ensure(
        PipelineState& pso,
        std::shared_ptr<::vitreo::graphics::BackendComputePipeline>& slot,
        const CompiledShader& shader);
    __attribute__((internal_linkage))
    bool lowered_raster_pass(ReplayState& st, const SharedText& msl,
                             std::unique_ptr<::vitreo::graphics::BackendPipeline>& slot,
                             ::vitreo::graphics::BackendBuffer* records, u64 records_offset,
                             ::vitreo::graphics::BackendBuffer* ids, u64 primitives,
                             ::vitreo::graphics::BackendBuffer* limit, u32 limit_word);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    bool lowered_per_vertex_pass(LoweredDraw& s, ::vitreo::graphics::BackendBuffer* records,
                                 u64 records_offset, ::vitreo::graphics::BackendBuffer* ids,
                                 u64 primitives);
    __attribute__((internal_linkage))
    bool lowered_geometry_raster(LoweredDraw& s, const GeometryExpansion& expansion);
    bool lowered_draw_produced(LoweredDraw& s, ::vitreo::graphics::BackendBuffer* produced,
                               u32 produced_offset, ::vitreo::graphics::BackendBuffer* produced_ids,
                               u32 vertices_per_primitive, u32 count,
                               ::vitreo::graphics::BackendBuffer* gpu_count, u32 gpu_count_offset,
                               bool primitive_ids, u32 primitive_id_offset);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    bool lowered_capture_instance(LoweredDraw& s, u32 instance);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    bool lowered_vertex_cull_pass(LoweredDraw& s, u32 record_offset);
    __attribute__((internal_linkage))
    bool lowered_tessellate(LoweredDraw& s, u32 record_offset, u32& hull_runs);
    /// Its steps, each reading what the one before wrote: the memory and the
    /// control words, the hull kernel, the tessellator counting (mode 0), the
    /// sums of the counts, the tessellator writing (mode 1).
    __attribute__((internal_linkage))
    bool lowered_tess_begin(LoweredDraw& s, LoweredTess& t, u32& hull_runs);
    __attribute__((internal_linkage))
    bool lowered_tess_hull(LoweredDraw& s, const LoweredTess& t, u32 record_offset);
    __attribute__((internal_linkage))
    bool lowered_tess_patches(LoweredDraw& s, const LoweredTess& t, u32 mode);
    __attribute__((internal_linkage))
    bool lowered_tess_scan(LoweredDraw& s, const LoweredTess& t);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    bool lowered_domain(LoweredDraw& s, const LoweredTess& t);
    /// The draw of the domain shader's vertices, in the draw's own pass.
    __attribute__((internal_linkage))
    bool lowered_tess_raster(LoweredDraw& s, const LoweredTess& t);
    /// Primitive assembly and the vertex capture of a GPU-sourced lowered
    /// draw, on the GPU timeline: vitreo_ia_resolve (ia_resolve.hpp) reads
    /// the argument block and writes the primitive keys and counts, and one
    /// relative capture draw, indirect from the resolved block, records
    /// every instance. @p primitives is the capacity the later passes are
    /// sized for; @p resolved holds the GPU counts.
    bool assemble_on_gpu(
        ReplayState& st, bool indexed,
        const ::vitreo::graphics::BackendIndirectArgs& indirect, u32 group,
        ::vitreo::graphics::PrimitiveAssembly assembly, bool tess, u32 record_vec4s,
        const std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides,
        std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& kept,
        u32& primitives, ::vitreo::graphics::BackendBuffer*& records,
        ::vitreo::graphics::BackendBuffer*& ids,
        std::shared_ptr<::vitreo::graphics::BackendBuffer>& resolved);
    /// Whether every pass of a tessellated draw takes its buffers at an
    /// offset: only the domain shader's triangles reach the rasterizer (no
    /// geometry shader, stream output, raster emulation or statistics).
    [[nodiscard]] bool tessellation_pooled(const ReplayState& st) const;
    /// assemble_on_gpu's capture draw into @p records (at @p record_offset),
    /// indirect from what the resolve wrote to @p resolved.
    bool capture_on_gpu(
        ReplayState& st, bool indexed,
        const std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides,
        ::vitreo::graphics::BackendBuffer* records, u64 record_offset,
        ::vitreo::graphics::BackendBuffer* resolved, const cmd::DrawIndexed* known = nullptr);
    /// The input-assembler streams of @p call from st.vbs: one backend
    /// stream per slot the layout reads (an unbound one reads zeros), or,
    /// for a vertex-pulling layout (GraphicsState::vertex_pulling), the
    /// pull table of every slot's {address, stride, SizeInBytes}.
    /// A capture drawing instance @p instance of a draw from
    /// StartInstanceLocation @p start alone (first instance start +
    /// instance) passes both, so pulled per-instance data steps as in the
    /// real draw (VERTEX_PULL_TABLE_HEADER).
    /// A per-corner cull draw's list (graphics::VERTEX_PULL_TABLE_INDEX_BUFFER
    /// and _DRAW): the index buffer (null when non-indexed) and the draw's
    /// start and base vertex.
    struct CornerFetch {
        ::vitreo::graphics::BackendBuffer* index_buffer{nullptr};
        u64 index_offset{0};
        u32 index_size{0};
        u32 index_bytes{0};
        u32 start{0};
        u32 base_vertex{0};
        bool share_peers{false};
        /// The instanced cull index pass (VERTEX_PULL_TABLE_DRAW words 2, 3):
        /// triangles per instance and indexes per instance; 0 otherwise.
        u32 triangles{0};
        u32 modulus{0};
        /// Original start instance per argument-producing point.
        std::span<const u32> instance_starts;
    };
    /// @p corner: pull every input (whatever the pipeline's layout) and
    /// fill the corner entries; the index buffer is made resident through
    /// a vertex-buffer slot the draw leaves unbound. False when none is.
    bool bind_vertex_streams(ReplayState& st, ::vitreo::graphics::BackendDrawCall& call,
                             bool per_instance_capture = false, u32 start = 0,
                             u32 instance = 0, const CornerFetch* corner = nullptr,
                             bool force_pull = false);
    /// The pipeline whose vertex program this draw can run: @p pso, whose
    /// program reads @p reads through the draw's record, or the one with the
    /// general programs (null when there is none). @p record: what
    /// bind_vertex_record has to fill, null for nothing.
    [[nodiscard]] PipelineState* vertex_program(ReplayState& st, PipelineState& pso,
                                                const VertexRecord& reads,
                                                const VertexRecord*& record);
    /// Every stream of @p reads lies on whole dwords, and each of its views
    /// is empty or has a texture of the class the shader declares. Leaves the
    /// views' heap slots in m_record_slots.
    [[nodiscard]] bool vertex_record_fits(ReplayState& st, const CompiledShader& vs,
                                          const VertexRecord& reads);
    /// Fills and binds the record @p call's vertex program reads, after
    /// vertex_record_fits and the stage's own bindings.
    [[nodiscard]] bool bind_vertex_record(ReplayState& st, ::vitreo::graphics::BackendDrawCall& call,
                                          const VertexRecord& record);
    /// Constant buffers a flat-bound lowered stage reads, from the graphics
    /// root signature. Unbound slots read as empty (limit 0).
    bool bind_flat_constants(
        ReplayState& st, u32 visibility, const CompiledShader& shader,
        std::array<const ::vitreo::graphics::BackendBuffer*,
                   ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS>& buffers,
        std::array<u64, ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS>&
            offsets,
        std::vector<u32>& push);
    bool dispatch(ReplayState& st, const cmd::Dispatch& d,
                  const ::vitreo::graphics::BackendIndirectArgs* indirect = nullptr,
                  const ClosedComputeBindingPlan* compute_bindings = nullptr);
    /// DispatchMesh, or (with @p indirect) one DISPATCH_MESH command of
    /// ExecuteIndirect whose arguments the GPU reads.
    void dispatch_mesh(ReplayState& st, const cmd::DispatchMesh& d,
                       const ::vitreo::graphics::BackendIndirectArgs* indirect = nullptr);
    /// One view instance of dispatch_mesh.
    void dispatch_mesh_view(ReplayState& st, const cmd::DispatchMesh& d,
                            const ::vitreo::graphics::BackendIndirectArgs* indirect);
    /// A raster-capture mesh draw (d3d12_replay_mesh.cpp): @p call (and its
    /// device-staging @p chunks) appends the surviving primitives to a
    /// capture in a pass of its own, then pass C draws them.
    bool submit_mesh_raster(
        ReplayState& st, ::vitreo::graphics::BackendDrawCall& call,
        const std::vector<std::pair<std::array<u32, 3>, std::array<u32, 3>>>& chunks);
    /// An indirect DispatchMesh resolved on the GPU into the chunks of a
    /// device-staging mesh pipeline without an amplification shader.
    bool submit_mesh_indirect_chunks(ReplayState& st, ::vitreo::graphics::BackendDrawCall& call,
                                     const ::vitreo::graphics::BackendIndirectArgs& indirect);
    /// Target-independent / conservative rasterization pass C
    /// (raster_emulation.hpp) over @p primitives triangles of @p records,
    /// through record ids at @p ids, up to the GPU's count at word
    /// @p limit_word of @p limit (at @p limit_offset) when bound.
    bool raster_pass_c(ReplayState& st, const SharedText& msl,
                       std::unique_ptr<::vitreo::graphics::BackendPipeline>& slot,
                       ::vitreo::graphics::BackendBuffer* records, u64 records_offset,
                       ::vitreo::graphics::BackendBuffer* ids, u64 primitives,
                       ::vitreo::graphics::BackendBuffer* limit, u64 limit_offset, u32 limit_word);
    /// @p bytes of an indirect argument block as the GPU leaves them after
    /// all work recorded so far (an ordered copy and a wait).
    bool read_indirect_words(const ::vitreo::graphics::BackendIndirectArgs& indirect, u32* words,
                             usize bytes);
    /// ViewInstancingTier 3 of a mesh pipeline whose amplification or mesh
    /// shader runs once (d3d12_replay_view_mesh.cpp).
    void dispatch_mesh_views(ReplayState& st, const cmd::DispatchMesh& d,
                             const ::vitreo::graphics::BackendIndirectArgs* indirect);
    /// CPU-visible upload space: @p bytes at @p host, which the GPU reads
    /// at (@p buffer, @p offset). At the alignment of a constant buffer the
    /// rest of the last 256 bytes reads 0; a smaller one (a power of two) is
    /// for words only the runtime's own code reads, none past their end.
    bool reserve(usize bytes, ::vitreo::graphics::BackendBuffer*& buffer, u64& offset,
                 u8*& host, u64 alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    /// @p bytes of @p r at @p offset as the GPU leaves them after all work
    /// recorded so far (submits and waits).
    bool gpu_read(Resource& r, u64 offset, void* out, usize bytes);
    void query(ReplayState& st, const cmd::Query& c);
    void resolve_query(const cmd::ResolveQuery& c);
    /// Before a copy into @p r: deferred query values in a READBACK buffer
    /// are written first (Frontend::order_after_resolves). False when a
    /// translation cannot order them.
    [[nodiscard]] bool order_readback_write(const Resource* r, u64 serial);

    // -- PIPELINE_STATISTICS / SO_STATISTICS (d3d12_replay_statistics.cpp) --
    /// GPU work a statistics query counts from one draw, recorded before the
    /// draw (input assembly) and after it (the clipper over the vertex
    /// shader's captured outputs, vitreo_stats_primitives).
    struct StatisticsDraw {
        std::shared_ptr<::vitreo::graphics::BackendBuffer> record;
        std::shared_ptr<::vitreo::graphics::BackendBuffer> capture;
        std::shared_ptr<::vitreo::graphics::BackendBuffer> ids;
        std::shared_ptr<::vitreo::graphics::BackendBuffer> resolved;
        ::vitreo::graphics::StatsKernelParams clip{};
        bool active{false};
    };
    [[nodiscard]] bool pipeline_statistics_open(const ReplayState& st) const;
    /// The vertices of a primitive (1, 2, 3) when this draw culls its
    /// vertex shader's SV_CullDistance in the draw itself
    /// (Frontend::corner_variant); 0 for the capture + pass C path.
    /// @p bytes of the cull index pass's output for work recorded now
    /// (ReplayResources::cull_index_current); false when none can be had.
    [[nodiscard]] bool cull_index_scratch(u64 bytes,
                                          ::vitreo::graphics::BackendBuffer*& buffer,
                                          u64& offset);
    [[nodiscard]] u32 cull_in_draw_vertices(const ReplayState& st) const;
    /// The open interval's pipeline record (opened on first use and handed
    /// to every open statistics query); null when none is open or it could
    /// not be allocated (then every counter is marked unmeasured).
    std::shared_ptr<::vitreo::graphics::BackendBuffer> statistics_record(ReplayState& st);
    void add_statistic(ReplayState& st, u32 counter, u64 value);
    /// A mesh draw in an open PIPELINE_STATISTICS interval: the record its
    /// counting pipeline adds to (null when it cannot be counted, which is
    /// then reported), and the pipeline in @p pipeline.
    std::shared_ptr<::vitreo::graphics::BackendBuffer> mesh_statistics(
        ReplayState& st, const ::vitreo::graphics::BackendPipeline*& pipeline);
    void statistics_unmeasured(ReplayState& st, u32 bits, const char* why);
    /// Where a stream-output pass adds its {needed, written} counts: the
    /// open SO_STATISTICS interval, or scratch nobody reads.
    ::vitreo::graphics::BackendBuffer* so_statistics_record(ReplayState& st);
    /// A draw that reaches the rasterizer without a lowered stage:
    /// IAVertices, IAPrimitives, VSInvocations, CInvocations (CPU when the
    /// draw is direct and non-indexed, else vitreo_ia_resolve +
    /// vitreo_stats_vertices), and the clipper plan @p plan for CPrimitives.
    void count_draw(ReplayState& st, bool indexed, const cmd::DrawIndexed& d,
                    const ::vitreo::graphics::BackendIndirectArgs* indirect,
                    bool rasterized, StatisticsDraw& plan);
    void finish_statistics_draw(StatisticsDraw& plan);
    /// A lowered draw's input assembly, from the CPU-assembled keys of one
    /// instance (@p ids, @p group keys a primitive).
    void count_lowered_input(ReplayState& st, const std::vector<u32>& ids,
                             u32 group, u32 vertex_count, u32 instances,
                             bool tessellated);
    /// One geometry expansion (vitreo_stats_geometry).
    void count_geometry(ReplayState& st, u32 invocations,
                        ::vitreo::graphics::BackendBuffer* counter,
                        ::vitreo::graphics::BackendBuffer* expanded, bool rasterized);
    /// One software-tessellator batch (vitreo_stats_tessellation).
    /// CInvocations / CPrimitives of a raster-emulated draw of the vertex
    /// shader's own triangles: @p primitives triangles whose record ids are
    /// at @p ids, clipped over the captured @p records from byte
    /// @p records_offset (PipelineState::RasterProgram::clip).
    void count_raster_clipper(ReplayState& st, u32 primitives,
                              ::vitreo::graphics::BackendBuffer* ids,
                              ::vitreo::graphics::BackendBuffer* records,
                              u32 records_offset, u32 record_vec4s);
    /// CInvocations / CPrimitives of @p primitives primitives of the
    /// captured vertex-shader records at @p records + @p records_offset,
    /// through their record ids (PipelineState::per_vertex_primitive each).
    void count_clip(ReplayState& st, ::vitreo::graphics::BackendBuffer* records,
                    u64 records_offset, ::vitreo::graphics::BackendBuffer* ids,
                    u64 primitives);
    void count_tessellation(ReplayState& st, u32 vpp, u32 index_capacity,
                            ::vitreo::graphics::BackendBuffer* block,
                            ::vitreo::graphics::BackendBuffer* indices,
                            ::vitreo::graphics::BackendBuffer* records, u32 record_vec4s,
                            bool rasterized);
    void count_dispatch(ReplayState& st, const cmd::Dispatch& d,
                        const ::vitreo::graphics::BackendIndirectArgs* indirect);
    /// D3D11.3 15.2 (the pipeline D3D12 runs): rasterization is disabled
    /// when the pixel shader is NULL and depth and stencil are both off.
    [[nodiscard]] bool rasterization_disabled(const ReplayState& st) const;
    void set_predication(ReplayState& st, const cmd::SetPredication& c);
    __attribute__((internal_linkage))
    void execute_indirect(ReplayState& st, const cmd::ExecuteIndirect& c);
    __attribute__((internal_linkage))
    void write_immediate(const cmd::WriteImmediate& c);
    void copy_texture_region(const cmd::CopyTextureRegion& c);
    void resolve(Resource& dst, Resource& src, const cmd::ResolveSubresource& c);
    /// ResolveSubresourceRegion ENCODE_ / DECODE_SAMPLER_FEEDBACK
    /// (d3d12_replay_feedback.cpp).
    void transcode_feedback(Resource& dst, Resource& src, const cmd::ResolveSubresource& c);
    __attribute__((internal_linkage))
    void copy_volume_footprint(const cmd::CopyTextureRegion& c, Resource& buffer,
                               Resource& texture, bool to_buffer);
    __attribute__((internal_linkage))
    void copy_depth_stencil_plane(const cmd::CopyTextureRegion& c,
                                  Resource& buffer, Resource& texture, u32 mip,
                                  u32 slice, u32 plane, bool to_buffer);
    void copy_resource(const cmd::CopyResource& c);
    void clear_render_target(const cmd::ClearRenderTarget& c);
    void clear_depth_stencil(const cmd::ClearDepthStencil& c);
    void discard_resource(const cmd::DiscardResource& c);
    void clear_unordered_access(const cmd::ClearUnorderedAccess& c);
    bool fill_buffer_with_element(::vitreo::graphics::BackendBuffer* buffer, u64 begin,
                                  std::span<const u8> element, u64 span);
    __attribute__((internal_linkage))
    void set_root_signature(ReplayState& st, const cmd::SetRootSignature& c);
    /// run's render-pass suspend / resume phases (d3d12_replay.cpp): the
    /// viewed subresource or W-slice box copied, and the local copy taken
    /// on SUSPENDING_PASS and put back on RESUMING_PASS.
    __attribute__((internal_linkage))
    bool copy_surface(::vitreo::graphics::BackendTexture2D* dst,
                      ::vitreo::graphics::BackendTexture2D* src,
                      const cmd::RenderPassSurface& surface);
    __attribute__((internal_linkage))
    bool copy_volume(::vitreo::graphics::BackendTexture3D* dst,
                     ::vitreo::graphics::BackendTexture3D* src,
                     const cmd::RenderPassSurface& surface);
    __attribute__((internal_linkage))
    void take_local(const cmd::RenderPassSuspend& c);
    __attribute__((internal_linkage))
    void resume_local(ReplayState& st, const cmd::RenderPassResume& c);
    // -- raytracing (d3d12_replay_raytracing.cpp) --
    void dispatch_rays(ReplayState& st, const cmd::DispatchRays& c);
    /// During dispatch_rays: what the megakernel's reserved bindings
    /// (CompiledShader::rt_reserved) are bound to.
    struct RtDispatchBindings {
        std::array<u64, 4> tables{};
        ::vitreo::graphics::BackendBuffer* constants{nullptr};
        u64 constants_offset{0};
        /// Local root descriptors (dxil_raytracing.hpp): the VA of each
        /// element of each view array (element 0 null), and the
        /// translation buffer.
        std::vector<std::vector<u64>> local_views;
        ::vitreo::graphics::BackendBuffer* translation{nullptr};
        u64 translation_offset{0};
        u32 translation_words{0};
    };
    /// The records' local root descriptors into @p b and the record bases
    /// into @p words; false (nothing dispatched) when they cannot be read.
    bool resolve_local_views(const StateObject& so, const cmd::DispatchRays& c, u32* words,
                             RtDispatchBindings& b);
    const RtDispatchBindings* rt_dispatch_{nullptr};
    /// A direct draw sent through assemble_on_gpu (draw_view): the most
    /// primitives and vertex records it can produce, so the passes are sized
    /// for it rather than for the indirect capacity. 0: unknown (indirect).
    u32 lowered_primitive_bound_{0};
    u32 lowered_record_bound_{0};
    /// A slice of a direct draw's instances (view_draw_gpu_assembled): its
    /// capture draws first instance StartInstanceLocation + bias, and
    /// SV_InstanceID / per-instance pulls add the bias back so instance j
    /// of the slice is instance bias + j of the draw.
    /// Where assemble_on_gpu placed the ids and records it returned (offsets
    /// in pooled scratch, 0 in buffers of their own), and their bytes.
    u64 lowered_ids_offset_{0};
    u64 lowered_records_offset_{0};
    u64 lowered_scratch_bytes_{0};
    bool lowered_sliced_{false};
    /// The draw's counts are its own (no index buffer, no argument buffer of
    /// the guest): draw_lowered may assemble it on the CPU (assemble_known).
    bool lowered_known_{false};
    u32 lowered_instance_start_{0};
    u32 lowered_instance_bias_{0};
    struct PreparedInstanceCull {
        ::vitreo::graphics::BackendPipeline* pipeline{nullptr};
        ::vitreo::graphics::BackendBuffer* flags{nullptr};
        u64 offset{0};
        ::vitreo::graphics::BackendBuffer* index_buffer{nullptr};
        u64 index_offset{0};
    };
    std::unordered_map<const Command*, PreparedInstanceCull> prepared_instance_culls_;
    bool preparing_instance_cull_{false};
    bool instance_cull_barrier_pending_{false};
    /// The list's barriers order what cmd::Barrier::common says.
    bool common_orders_{false};
    bool instance_cull_indirect_pending_{false};
    struct InstanceCullArgsBatch {
        const CommandStore& commands;
        usize first;
        std::span<const u32> starts;  ///< one command each, from `first`
    };
    const InstanceCullArgsBatch* instance_cull_args_batch_{nullptr};
    bool instance_cull_eligible(const ReplayState& st, const cmd::DrawIndexed& counts) const;
    usize prepare_instance_cull_window(const CommandStore& commands, usize first,
                                      const ReplayState& st);
    /// Cull-distance, geometry-shader and tessellated draws prepared ahead
    /// of their render pass (hoist_window). A geometry or tessellated draw's
    /// whole expansion (resolve, capture, then the geometry kernel or hull,
    /// tessellator and domain) is prepared, the same step of every draw of
    /// the run together, so a run costs a few encoders and its draws none.
    ///
    /// Why: a GPU-assembled draw's resolve dispatch and capture pass each end the
    /// open render pass, so every one draws its pass C into a pass that is
    /// stored out and loaded back twice. The draws of a run of commands that
    /// changes nothing their vertex inputs read have their resolve and capture
    /// recorded first, in one stretch, and each draw then records only its
    /// pass C from what was kept here.
    struct HoistedSlice {
        cmd::DrawIndexed part{};
        ::vitreo::graphics::BackendIndirectArgs args{};
        u32 primitives{0};
        ::vitreo::graphics::BackendBuffer* records{nullptr};
        ::vitreo::graphics::BackendBuffer* id_buffer{nullptr};
        u32 records_base{0};
        u64 id_offset{0};
        std::shared_ptr<::vitreo::graphics::BackendBuffer> resolved{};
        std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>> kept{};
        LoweredSmallBlocks small{};
        /// LoweredDraw::known_per_instance.
        u32 known_per_instance{0};
        /// A tessellated draw: what its raster draw reads (set once the
        /// domain kernel is recorded).
        std::optional<LoweredTess> tess{};
        /// A geometry-shader draw: the same, of its kernel.
        std::optional<GeometryExpansion> geometry{};
    };
    struct HoistedDraw {
        std::vector<HoistedSlice> slices;
        /// Every slice of the draw was prepared (else it runs unhoisted).
        bool complete{false};
        /// Scratch bytes its slices hold until the draw records pass C.
        u64 bytes{0};
    };
    std::unordered_map<const Command*, HoistedDraw> hoisted_;
    /// The command run() is executing (the hoisted_ key of a draw).
    const Command* current_command_{nullptr};
    /// While hoist_window prepares a draw: where its slices go.
    HoistedDraw* hoist_prepare_{nullptr};
    /// While a prepared draw records pass C: the slice it draws.
    HoistedSlice* hoist_consume_{nullptr};
    /// While hoist_expansions records an expansion: its domain kernel is the
    /// last step, and where a geometry kernel's outputs go.
    bool hoist_tess_{false};
    GeometryExpansion* hoist_geometry_{nullptr};
    /// While one step of several prepared draws is recorded:
    /// BackendDispatchCall::independent_group of its dispatches, else 0.
    u32 independent_group_{0};
    /// The instances past the first of a draw's primitive ids
    /// (vitreo_ia_replicate), after its resolve.
    struct IdReplication {
        ::vitreo::graphics::BackendComputePipeline* kernel{nullptr};
        ::vitreo::graphics::BackendBuffer* ids{nullptr};
        u64 ids_offset{0};
        ::vitreo::graphics::BackendBuffer* resolved{nullptr};
        u32 vertices_per_primitive{0};
        u32 groups{0};
    };
    bool replicate_ids(const IdReplication& r, u32 independent_group);
    /// Scratch for the passes of a lowered draw: Frontend::lowered_scratch,
    /// or translated_scratch while translating at Close.
    bool lowered_scratch(u64 bytes, ::vitreo::graphics::BackendBuffer*& buffer, u64& offset);
    /// Start it again unless a prepared draw still waits for its last pass.
    void lowered_scratch_rewind();
    /// Those of the tessellated draws hoist_window prepares: one step.
    std::vector<IdReplication> hoist_replications_;
    /// While translating at Close: false, with the translation stopped, when
    /// the stage binds what the operations cannot carry to execution (a
    /// CBV/SRV/UAV record copied per slot, a sampler record outside a
    /// sampler heap the translation snapshotted, tiled residency words).
    bool close_translatable(const ReplayState& st, const CompiledShader& shader,
                            bool sampler_fast_hit);
    /// While translating at Close: note that the operations bind @p heap's
    /// window @p table and read the slots of m_window_ranges and those from
    /// @p suffix_begin on. False, with the translation stopped, when an
    /// earlier operation bound another table of the same window.
    bool note_close_window(const DescriptorHeap& heap,
                           ::vitreo::graphics::BackendDescriptorTable* table,
                           ::vitreo::graphics::BackendBuffer* side,
                           const HeapWindowRegions& regions, u32 suffix_begin);
    /// Apply @p command to @p st when it only sets state (no GPU work, no
    /// frontend side effect); false for every other command.
    bool apply_state(const Command& command, ReplayState& st);
    /// Whether the draw @p st is about to make is a GPU-assembled
    /// cull-distance, geometry-shader or tessellated draw hoist_window can
    /// prepare.
    bool lowered_hoistable(const ReplayState& st, bool indexed);
    /// The expansions of the geometry-shader and tessellated draws @p drawn
    /// (their commands and the state each is drawn with), whose resolve
    /// hoist_window recorded, and the capture of the tessellated ones. A draw
    /// that cannot be recorded leaves hoisted_.
    void hoist_expansions(std::vector<std::pair<const Command*, ReplayState>>& drawn);
    /// Prepare the hoistable draws from commands[first] on (see HoistedDraw).
    void hoist_window(const CommandStore& commands, usize first,
                      const ReplayState& st);
    /// Bind the top-level structure at @p va (an empty one when @p va names
    /// none: a NULL acceleration structure misses every ray).
    bool bind_acceleration_structure(::vitreo::graphics::BackendDescriptorTable& t, unsigned slot, u64 va);
    /// @p bytes from the CPU into guest GPU memory at @p va, in stream order.
    bool write_va(const u64 va, const void* data, usize bytes);
    bool copy_va(u64 dst, u64 src, u64 bytes);
    /// @p bytes at @p va as the GPU leaves them after everything recorded.
    bool read_va(u64 va, void* out, usize bytes);
    /// Device-local scratch kept until the GPU is past this recording.
    ::vitreo::graphics::BackendBuffer* transient_buffer(u64 bytes);
    /// The record at @p va with a backend structure of at least
    /// @p backend_bytes (not @p keep_off, an update's distinct source).
    AccelerationStructure* place_structure(u64 va, bool top_level, u64 backend_bytes,
                                           const ::vitreo::graphics::BackendAccelerationStructure* keep_off);
    bool build_bottom_geometry(const RtInputs::Geometry& g, ::vitreo::graphics::BackendBuffer* blob, u64 at,
                               ::vitreo::graphics::BackendRtGeometry& out);
    void build_acceleration_structure(const cmd::BuildAccelerationStructure& c);
    void copy_acceleration_structure(const cmd::CopyAccelerationStructure& c);
    void deserialize_acceleration_structure(const cmd::CopyAccelerationStructure& c);
    void emit_postbuild(u64 dest, u32 type, const std::vector<u64>& sources);
};

}  // namespace vitreo::winapi::d3d12
