// SPDX-License-Identifier: LGPL-2.1-only
// @file d3d11_manager_command_records.inc
// @brief D3D11Manager class body, part 5 of 17: command records (deferred
//   recording, DeferredContext, Query, CommandList, Fence, ClassLinkage,
//   ClassInstance).
//
// A fragment of the D3D11Manager definition in d3d11.hpp, which
// includes it inside the class, in this order; not a standalone header.

    /// One ID3D11DeviceContext call a deferred context recorded, replayed on
    /// the executing context by ExecuteCommandList through the same method
    /// dispatch the guest reaches (impl_ContextMethod).
    ///
    /// Learn (ID3D11DeviceContext::ExecuteCommandList / FinishCommandList):
    /// nothing a deferred context records runs before the list executes, and
    /// its arguments are the values at record time. So every pointer argument
    /// is copied into the recording's guest arena and the recording keeps a
    /// reference on every object the call names; the replay reads those copies.
    struct RecordedCall {
        /// Context vtable slot, or kUploadMappedBlock (a deferred Map).
        u16 slot{0};
        u8 arg_count{0};
        /// Argument slots after `This`, as Marshaler::arg numbers them (x86:
        /// 32-bit stack slots). Pointer arguments point into the arena.
        std::array<u64, 10> args{};
        /// x64: XMM0-XMM3 low words, where the first four FLOAT arguments go
        /// (ClearDepthStencilView's Depth, SetResourceMinLOD's MinLOD).
        std::array<u32, 4> xmm{};
    };
    /// A deferred Map(WRITE_DISCARD): on replay, map the resource DISCARD on
    /// the executing context and copy the block into it (args: resource,
    /// subresource, block, bytes).
    static constexpr u16 kUploadMappedBlock = 0xFFFFu;
    /// A deferred context's debug marker (annotation_marker): on replay,
    /// emit it on the executing context (args: DebugMarkerKind, UTF-8 label
    /// in the arena, label bytes).
    static constexpr u16 kDebugMarker = 0xFFFEu;
    /// The CS worker's WRITE_DISCARD rename of a ring buffer
    /// (d3d11_cs_thread.cpp): install the slice the Map handed out (args:
    /// buffer, D3D11RingLease::PreparedSlice slab, large, offset, guest).
    static constexpr u16 kCsRetarget = 0xFFFDu;
    /// The CS worker's mapping state of a ring buffer after a Map
    /// WRITE_NO_OVERWRITE or an Unmap (args: buffer, mapped, map type).
    static constexpr u16 kCsMapState = 0xFFFCu;

    /// Guest memory owned by one recording: copies of pointer arguments,
    /// deferred-Map blocks and the replay frame. Freed with the recording.
    struct GuestArena {
        struct Chunk {
            GuestAddr base{0};
            usize size{0};
            usize used{0};
        };
        std::vector<Chunk> chunks;
    };

    /// What a deferred context has recorded since it was created or last
    /// finished; FinishCommandList hands it to the ID3D11CommandList.
    struct DeferredRecording {
        std::vector<RecordedCall> calls;
        /// One internal reference per named object, in first-use order.
        /// A held object cannot be destroyed/recycled while recording lives.
        std::vector<GuestAddr> held_objects;
        std::unordered_set<GuestAddr> held_object_keys;
        /// One reference per object, not per call that names it (a command
        /// list lives long). A CS chunk lives for microseconds: a retain per
        /// call is cheaper than the set (d3d11_cs_thread.cpp).
        bool dedupe_holds{true};
        GuestArena arena;
        /// The bindings the list starts from: the deferred context's state
        /// when recording began (a FinishCommandList(TRUE) preserves it), held.
        /// Empty means the default state.
        std::optional<ContextBindings> initial;
        /// Scratch for the synthetic call frame of each replayed call.
        GuestAddr replay_frame{0};

        // -- Translated runs. An eligible draw is translated when it is
        // recorded, on the recording thread, into `translated` -- a relocated
        // capture (backend_command_stream.hpp): its buffer bindings are
        // resolved when the list executes, so it still sees the storage and
        // contents of that moment (Learn, ExecuteCommandList). `calls` stays
        // whole: it is the replay of every run below that is not translated,
        // and of the whole list whenever ExecuteCommandList cannot splice.
        /// One stretch of `calls`, in order; together they cover `calls`.
        struct Run {
            enum class Kind : u8 {
                /// Replayed through the method dispatch at execute.
                Replay,
                /// Its draws were translated (ops [op_begin, op_end) of
                /// `translated`); its setters were already applied to them,
                /// and nothing else is in it.
                Translated,
            };
            /// The bindings a Replay run starts from. Its first call needs
            /// the executing context's bindings to be the deferred
            /// context's at that point, which translated runs before it did
            /// not replay.
            enum class Entry : u8 {
                /// The list's start state: the first run only.
                Start,
                /// None needed: its calls read no binding (uploads, copies,
                /// UpdateSubresource, clears, markers). A setter is never
                /// replayed in such a run.
                None,
                /// snapshots[snapshot].
                Snapshot,
            };
            Kind kind{Kind::Replay};
            Entry entry{Entry::Start};
            u32 snapshot{0};
            u32 call_begin{0};
            u32 call_end{0};
            u32 op_begin{0};
            u32 op_end{0};
            /// Translated draws in the run, for the accounting at execute.
            u32 draws{0};
        };
        std::vector<Run> runs;
        /// The Entry::Snapshot bindings, each holding a reference on every
        /// object it names (as `initial` does).
        std::vector<ContextBindings> snapshots;
        /// The translated draws' ops; null until a draw is translated.
        std::unique_ptr<::vitreo::graphics::BackendCommandList> translated;
        u32 translated_draws{0};
        /// One successful canonical capture for identical consecutive calls.
        /// Its payload owns its bytes; copied draws remain late-bound.
        RecordedCall repeat_call;
        /// Nonzero once the repeated draw is a stepped indirect run: the byte
        /// step between its argument records. repeat_call then holds the
        /// run's last offset.
        u32 repeat_stride{0};
        usize repeat_next_call{0};
        usize repeat_begin{0};
        usize repeat_end{0};
        bool repeat_valid{false};
        /// The state-only eligibility checks read immutable descriptions and
        /// this context's bindings. Reuse them only across consecutive draws;
        /// every intervening recorded call invalidates this sequence stamp.
        usize eligibility_next_call{0};
        bool eligibility_valid{false};
        bool eligibility_indexed{false};
        const char* eligibility_refusal{nullptr};
        /// texture_backend_gen() when the first draw was translated: a
        /// texture's backend object replaced since (ResizeBuffers) makes the
        /// captured attachments stale, and the list is replayed instead.
        u64 texture_backend_gen{0};
        /// No further draw is translated (the backend list could not be
        /// made, or the texture backends changed while recording).
        bool translate_stopped{false};
        /// A nested list containing counting-query commands can change the
        /// executing context's query brackets, which are not binding state.
        bool has_counting_queries{false};
        /// ExecuteCommandList moved the translated ops into the stream; a
        /// later execute replays the whole list.
        bool spliced{false};
    };

    /// A deferred context is its own COM object (Learn,
    /// ID3D11Device::CreateDeferredContext): own reference count, own
    /// private data, own annotation facet, and one reference on its device.
    struct DeferredContext : d3d11::CountedRecord {
        GuestAddr device_owner{0};
        GuestAddr annotation_interface{0};
        u32 context_flags{0};
        PrivateDataStore private_data;
        std::unique_ptr<DeferredRecording> recording;
        /// The last finished list's translated operations and relocations:
        /// the capacity the next one starts with (reserve_relocated). One
        /// context records lists alike from frame to frame.
        usize last_translated_ops{0};
        usize last_translated_relocs{0};
        /// Per (resource, subresource): the block the last WRITE_DISCARD Map
        /// of this recording handed out. WRITE_NO_OVERWRITE maps the same
        /// block, and without one fails with
        /// D3D11_ERROR_DEFERRED_CONTEXT_MAP_WITHOUT_INITIAL_DISCARD.
        struct Mapping {
            GuestAddr block{0};
            bool mapped{false};
        };
        std::map<std::pair<GuestAddr, u32>, Mapping> mappings;
        /// Record-time brackets only: global query state/data must remain
        /// untouched until execution. Queries are not ClearState/Finish state.
        std::unordered_set<GuestAddr> recording_queries;
        /// This context's own ImmediateScratch, should it execute draws
        /// itself (scratch_for); unallocated while it only records.
        std::shared_ptr<ImmediateScratch> scratch;
        /// The context's lane: taken by its calls only while its device is
        /// multithread-protected. Pooled, recycled at destruction.
        graphics_locks::ContextLane* lane{nullptr};
    };

    struct Query : d3d11::RecordHeader {
        GuestAddr interface_address{0};
        GuestAddr device_owner{0};
        u32 query_type{0};
        u32 misc_flags{0};
        /// D3D11.3 20.3: a new query is signaled with no data; Begin starts
        /// building (Begin/End types only); End issues it. GetData on a
        /// never-issued or building query is DXGI_ERROR_INVALID_CALL
        /// (measured).
        enum class State : u8 { NeverIssued, Building, Issued };
        State state{State::NeverIssued};
        /// The context that is building it (State::Building only).
        GuestAddr building_context{0};
        /// A predicate type (query_type_is_predicate): answers
        /// QI(ID3D11Predicate) and may be passed to SetPredication, whichever
        /// of CreateQuery / CreatePredicate made it.
        bool predicate{false};
        /// EVENT / TIMESTAMP / TIMESTAMP_DISJOINT: the command-stream point
        /// the last End recorded. GetData reports S_FALSE until the GPU has
        /// finished the work before it, and a TIMESTAMP reads its GPU time.
        /// OCCLUSION* / PIPELINE_STATISTICS use it only when the backend does
        /// not track submission generations.
        std::shared_ptr<::vitreo::graphics::GpuTimestamp> gpu_point;
        /// Only when the backend cannot time GPU work (no gpu_point).
        u64 host_ticks_at_end{0};
        /// DIAGNOSTIC (transfer log): the frame of the last End, and the
        /// GetData calls since it.
        u64 diag_end_frame{0};
        u32 diag_polls{0};
        /// OCCLUSION* / PIPELINE_STATISTICS: the newest submission generation
        /// holding GPU work the bracket counted (0: none). The data is final
        /// once that generation has completed.
        u64 last_work_generation{0};
        /// The submission generation gpu_point was recorded into (0: not
        /// tracked). GetData flushes only while that one is still open.
        u64 point_generation{0};
        /// ... and whether some of it was recorded where no generation is
        /// tracked, in which case End records gpu_point instead.
        bool untracked_work{false};
        /// Stream-output queries: the stats records (graphics::SO_STATS_WORDS
        /// u32: {needed, written} per stream) of every streaming draw between
        /// Begin and End, written by the GPU accounting and summed once the
        /// bracket's work completed. An overflow predicate is TRUE when
        /// needed > written (for its stream; any stream for the plain one).
        std::vector<std::shared_ptr<::vitreo::graphics::BackendBuffer>> so_stats;
        /// OCCLUSION / OCCLUSION_PREDICATE: the Begin/End intervals of the
        /// context this bracket spans. Each interval is one GPU counter shared
        /// by every bracket open during it, so overlapping brackets each sum
        /// exactly their own draws (D3D11.3 20.3.4).
        std::vector<std::shared_ptr<::vitreo::graphics::GpuOcclusionCounter>>
            occlusion_intervals;
        /// A draw in the bracket could not be counted (no backend counter).
        bool occlusion_unmeasured{false};
        /// PIPELINE_STATISTICS: the 11 UINT64s of
        /// D3D11_QUERY_DATA_PIPELINE_STATISTICS the CPU counted (indexed by
        /// PipelineStatistic, the struct order), a mask of those a draw
        /// could not count (pipeline_statistic_bit), and the argument blocks
        /// of the indirect dispatches in the bracket, copied on the GPU
        /// timeline when they ran and folded in once that work completed.
        std::array<u64, 11> pipeline{};
        u32 pipeline_unmeasured{0};
        struct PendingArguments {
            std::shared_ptr<::vitreo::graphics::BackendBuffer> arguments;
            u64 threads_per_group{0};
        };
        std::vector<PendingArguments> pending_arguments;
        /// The GPU statistics records (graphics::STATS_RECORD_WORDS) of the
        /// intervals this bracket spans: the counters only the GPU knows,
        /// added to the CPU's once the bracket's work completed.
        std::vector<std::shared_ptr<::vitreo::graphics::BackendBuffer>>
            statistics_records;
        /// D3D11_QUERY_DESC1::ContextType (CreateQuery1); 0 = ALL.
        u32 context_type{0};
        PrivateDataStore private_data;
    };

    /// An ID3D11CommandList: a closed recording produced by FinishCommandList.
    struct CommandList : d3d11::RecordHeader {
        GuestAddr interface_address{0};
        GuestAddr device_owner{0};
        u32 context_flags{0};
        std::unique_ptr<DeferredRecording> recording;
        PrivateDataStore private_data;
    };

    /// An ID3D11Fence: a guest handle onto a backend timeline.
    struct Fence : d3d11::RecordHeader {
        GuestAddr interface_address{0};
        GuestAddr device_owner{0};
        u32 flags{0};
        /// Shared: a blocking SetEventOnCompletion gives the device lock up
        /// and keeps the timeline alive if the fence is released meanwhile.
        std::shared_ptr<::vitreo::graphics::BackendFence> backend;
        PrivateDataStore private_data;
    };

    /// An ID3D11ClassLinkage (Learn ID3D11Device::CreateClassLinkage). It
    /// hands out class instances. It numbers every instance name and every
    /// class-type name it sees, in first-seen order, whether a shader
    /// created with it declares the name (its IFCE chunk, in chunk order)
    /// or GetClassInstance / CreateClassInstance asks for it (measured:
    /// g_red 0, g_green 1, g_abstract 2, "nope" 3 before any shader;
    /// d3d11_classlink_probe [desc] for names a shader registered first).
    /// InstanceId and TypeId are those numbers.
    struct ClassLinkage : d3d11::RecordHeader {
        GuestAddr interface_address{0};
        GuestAddr device_owner{0};
        /// The names below grow from CreateClassInstance / GetClassInstance
        /// (child methods, any thread) and from shader creation: their own
        /// record lock.
        d3d11::RecordLock names_lock;
        std::vector<std::string> instance_names;
        std::vector<std::string> type_names;
        PrivateDataStore private_data;
    };

    /// An ID3D11ClassInstance. GetClassInstance makes a new object on every
    /// call (measured "GetClassInstance twice same object=0") with only the
    /// instance name and ids; CreateClassInstance echoes its arguments with
    /// Created TRUE and only a type name (Learn GetInstanceName /
    /// GetTypeName). It keeps its linkage alive with a runtime reference.
    struct ClassInstance : d3d11::RecordHeader {
        GuestAddr interface_address{0};
        GuestAddr device_owner{0};
        GuestAddr linkage{0};
        std::string instance_name;
        std::string type_name;
        /// D3D11_CLASS_INSTANCE_DESC: InstanceId, InstanceIndex, TypeId,
        /// ConstantBuffer, BaseConstantBufferOffset, BaseTexture, BaseSampler,
        /// then the BOOL Created.
        std::array<u32, 7> desc{};
        bool created{false};
        PrivateDataStore private_data;
    };
