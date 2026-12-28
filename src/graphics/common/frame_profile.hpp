// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file frame_profile.hpp
/// @brief Where one guest frame's CPU and GPU time goes, from the graphics
/// frontend down to the Metal encoder: `VITREO_D3D12_PROFILE=1`.
///
/// Every number is a relaxed atomic added behind one cached flag, so a call
/// site costs one predictable branch when the profile is off and a clock read
/// plus an atomic add when it is on. Nothing is printed per event: once a
/// second the frontend's Present calls tick(), which writes one
/// `[d3d12-profile]` line of per-frame averages and resets the counters.
///
/// The profile names no application. It counts API families, replay phases,
/// encoder boundaries with their causes, CPU waits with their reasons and
/// draw-time pipeline compiles: what any guest's frame is made of.

#include <vitreo/common.hpp>

#include <atomic>
#include <time.h>
#include <vector>

namespace vitreo::graphics::frame_profile {

/// Times, in nanoseconds, summed over the report interval.
enum class Time : u8 {
    ApiRecord,       ///< command-list and allocator methods
    ApiExecute,      ///< ExecuteCommandLists (replay included)
    ApiPresent,      ///< IDXGISwapChain::Present*
    ApiSync,         ///< queue Signal/Wait, fence methods
    ApiPso,          ///< Create*PipelineState, state objects, libraries
    ApiResource,     ///< resources, heaps, views, descriptor copies, Map
    ApiOther,        ///< every other frontend method
    LockWait,        ///< time spent acquiring the frontend lock
    Replay,          ///< replay of recorded lists into backend work
    ReplayWait,      ///< of it: waiting for a list's translation at Close
    ReplayWindows,   ///< of it: checking a translation and syncing its heap windows
    ReplaySubmit,    ///< of it: submitting translated operations
    ReplaySerial,    ///< of it: lists replayed on the submission thread
    BackendFlush,    ///< the backend flush at the end of an Execute
    Encode,          ///< the Metal worker encoding one list
    CpuWait,         ///< CPU blocked on the GPU or a fence
    VariantCompile,  ///< draw-time pipeline variants built in replay
    PresentWait,     ///< frame-latency / drawable waits inside Present
    WindowSnapshot,  ///< select and copy dirty descriptor-heap slots
    WindowResolve,   ///< write the selected slots into the backend mirror
    WindowResidencyScalar, ///< Metal residency transitions for individual slot writes
    WindowResidencyBatch,  ///< Metal residency transitions in batched slot writes
    WindowTypedRawAddress, ///< device address lookup for typed heap views read as raw
    WindowTypedRawDecode,  ///< format and metadata packing for those heap views
    WindowTypedRawSide,    ///< writes to a typed-raw descriptor's side record
    WindowOrdinarySide,    ///< ordinary side record writes and tiled ID maintenance
    WindowNativeSlotClear, ///< native descriptor slot clearing minus residency
    WindowOrdinaryBufferInstall, ///< native CBV/raw/structured slot installation minus residency
    WindowOrdinaryResourceLookup, ///< serial-validated resource lookup for raw/structured descriptors
    WindowBindViewRouting, ///< dirty SRV/UAV diagnostic and routing checks
    WindowBindViewResourceLookup, ///< all serial resource lookups inside dirty bind_view
    WindowPreparedRunBuild, ///< collect and validate a candidate prepared SRV run
    WindowPreparedPublish, ///< backend prepared batch publication minus residency
    WindowCbvVaResolve, ///< CBV guest VA and range resolution
    WindowRawAddressResolve, ///< raw/structured view byte offset and overflow check
    DispatchUpload,  ///< staging allocation and copy during direct D3D12 compute binding
    DispatchAssemble, ///< build and record a Metal compute command
    DispatchPublish, ///< publish and classify a Metal dispatch's descriptor tables
    DispatchRecord,  ///< record the assembled Metal command into the submission queue
    DispatchPublishSlab,   ///< acquire and fill a transient compute argument slab slice
    DispatchPublishRetain, ///< gather and retain a transient compute table's handles
    Count
};

/// Event counts summed over the report interval.
enum class Counter : u8 {
    ApiCalls,
    Executes,
    ListsReplayed,
    Draws,           ///< draws replayed by the frontend
    Dispatches,      ///< dispatches replayed by the frontend
    ClosedComputeBindingHits, ///< direct dispatches using a Close-time binding route
    EncodedDraws,    ///< draws the Metal worker encoded
    EncodedDispatches,
    RenderEncoders,  ///< render encoders opened
    ComputeEncoders,
    HostOnlyLists,    ///< logical generations retired without a Metal command buffer
    BlitEncoders,
    PassesMerged,    ///< BeginPass folded into the open encoder
    PassesBegun,     ///< BeginPass ops seen by the encoder
    VariantCompiles,
    WindowResolves,  ///< descriptor-heap window slots resolved
    WindowSyncs,     ///< heap window synchronised for a draw
    WindowResidencyScalarCalls,
    WindowResidencyBatchCalls,
    WindowResidencyBatchSlots,
    WindowBufferBaseHits,    ///< native base recovered from a live buffer slot
    WindowBufferBaseQueries, ///< native GPU-address reads for dirty live buffer slots
    WindowBufferWordFastWrites, ///< ordinary retained-buffer slots updated directly
    WindowTypedBufferWordFastWrites, ///< retained-buffer direct updates that return a typed-raw address
    WindowTypedRawAddressCalls,
    WindowTypedRawDecodeCalls,
    WindowTypedRawSideWrites,
    WindowOrdinarySideWrites,
    WindowNativeSlotClearCalls,
    WindowOrdinaryBufferInstallCalls,
    WindowOrdinaryResourceLookupCalls,
    WindowBindViewCalls,
    WindowBindViewResourceLookupCalls,
    WindowCbvVaResolveCalls,
    WindowCbvVaMemoHits,
    WindowRawAddressResolveCalls,
    WindowParamUploadHits, ///< heap-window parameter upload reused in replay
    CbvPayloadUploadHits, ///< compute view-size, null or typed-bias upload reused
    DispatchPublishSlabSlices, ///< transient compute argument slices freshly published
    WindowPreparedBatches, ///< prepared texture batches accepted by the backend
    WindowPreparedRunBuildCalls,
    WindowPreparedRunSlots, ///< validated tokens collected for prepared batch attempts
    WindowPreparedPublishCalls,
    WindowPreparedFastPublishSlots, ///< prepared slots written without metadata cleanup
    ViewMemoHits,    ///< stage-table view binds skipped (unchanged slot)
    ParallelReplayLists,   ///< D3D12 lists replayed on parallel workers
    ParallelReplayAborts,  ///< parallel replays handed back to serial
    ResidencyDecls,  ///< resources declared resident (useResource/useHeap)
    UploadBytes,     ///< replay upload-ring bytes
    UploadChunks,    ///< upload-ring chunks newly created
    // Aligned bytes successfully reserved while binding a recorded Dispatch.
    DispatchUploadWindowParamsBytes,
    DispatchUploadViewSizesBytes,
    DispatchUploadCbvLimitsBytes,
    DispatchUploadNullFlagsBytes,
    DispatchUploadTypedBiasBytes,
    DispatchUploadRootConstantsBytes,
    DispatchUploadSamplerRecordsBytes,
    DispatchUploadTiledResidencyBytes,
    // Per-stage binding path of each replayed draw (bind_stage or
    // bind_flat_constants in Replayer's draw): one count per present stage.
    StageWindowDraws,   ///< stage with a heap-window register (bind_stage)
    StageLoweredDraws,  ///< stage bound slot by slot through bind_stage
    StageFlatDraws,     ///< constant-buffer-only stage (bind_flat_constants)
    ViewSlotsLowered,   ///< CBV/SRV/UAV slots with a source, bound per slot
    SamplerSlotsLowered,///< sampler slots with a source, bound per slot
    RabUploads,         ///< root argument blocks copied to the ring
    LateResolves,       ///< heap slots resolved at draw time (late classes)
    RootVaMemoMisses,   ///< root CBV/SRV/UAV VAs resolved without the memo
    WholeRecordedDraws, ///< draws the Metal recorder stored whole (not delta)
    DescriptorWriteBytes, ///< bytes written to descriptor mirrors at write time
    RootCbvSizeScans,///< root CBV/SRV/UAV size lookups
    LockContended,   ///< frontend lock acquisitions that had to wait
    WindowResolvesTiled,        ///< full mirror required by tiled residency
    WindowResolvesDirectUnknown,///< whole heap may be indexed dynamically
    WindowResolvesFull,         ///< other full-heap reach
    WindowResolvesSuffix,       ///< a root table whose reach ends at the heap end
    WindowLiteralTableSegments, ///< wide root-table segments using a literal slot proof
    WindowResolvesBounded,      ///< bounded root ranges and proven literal slots
    IndexClampDispatches,       ///< Metal indexed indirect normalization kernels
    IndexClampRecords,          ///< actual argument records visited by those kernels
    IndexClampBackingBytes,     ///< source allocation bytes per normalization dispatch
    IndexClampIssuedBytes,      ///< packed normalized argument bytes produced
    IndexClampCacheHits,        ///< lookups covered by an existing normalized run
    Count
};

[[nodiscard]] bool enabled() noexcept;

/// Tests: force the profile on or off (it is otherwise read once from the
/// environment).
void set_enabled_for_testing(bool on) noexcept;

/// Nanoseconds on a monotonic clock. On arm64 the generic timer is read
/// directly (a register read, not a call): the profile times every API call,
/// and clock_gettime cost as much as a short record call.
[[nodiscard]] inline u64 now_ns() noexcept {
#if defined(__aarch64__)
    u64 ticks;
    u64 frequency;
    asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (frequency == 24'000'000u) return ticks * 125u / 3u;
    return frequency != 0 ? ticks / frequency * 1'000'000'000u +
                                ticks % frequency * 1'000'000'000u / frequency
                          : clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#endif
}

void add(Time time, u64 ns) noexcept;
void add(Counter counter, u64 amount = 1) noexcept;

/// A render-encoder boundary and why it happened. @p reason is a string
/// literal (compared by address, counted per reason).
void note_break(const char* reason) noexcept;
/// The frontend issued internal GPU work (emulation dispatches, captures)
/// for one guest command, for @p reason (a literal, counted per reason).
void note_internal(const char* reason) noexcept;
/// The CPU waited @p ns for the GPU or a fence, for @p reason (a literal).
void note_wait(const char* reason, u64 ns) noexcept;
/// Whole API duration by static method name, for exclusive frontend calls.
/// Includes acquisition waits; separate from GPU/CPU waits above.
void note_exclusive_api(const char* reason, u64 ns) noexcept;

/// A live quantity (not per frame): @p name (a literal, compared by
/// address) moves by @p delta and is printed as live{name=value}. Up to 16
/// names; further ones are dropped.
void adjust_live(const char* name, i64 delta) noexcept;

/// Called once per guest Present: counts the frame, tracks the worst frame
/// interval and prints the line once a second.
void tick() noexcept;

/// Counters and internal{} reasons kept apart from the profile, to be added
/// later, any number of times (apply). A D3D12 list translated when it is
/// closed counts its work at each execution, as a list replayed then does,
/// and nothing when the translation is discarded.
struct CounterRecord {
    u64 counters[static_cast<usize>(Counter::Count)]{};
    std::vector<const char*> internal;
    void apply() const noexcept;
};
/// RAII: while alive, add(Counter) and note_internal on this thread land in
/// @p record instead of the profile.
class CounterCapture {
public:
    explicit CounterCapture(CounterRecord& record) noexcept;
    ~CounterCapture();
    CounterCapture(const CounterCapture&) = delete;
    CounterCapture& operator=(const CounterCapture&) = delete;

private:
    CounterRecord* m_previous;
};

/// A snapshot of the counters since the last take (tests and benchmarks).
struct Snapshot {
    u64 times[static_cast<usize>(Time::Count)]{};
    u64 counters[static_cast<usize>(Counter::Count)]{};
    u64 frames{0};
};
/// Read and reset every counter (and the reason tables).
[[nodiscard]] Snapshot take() noexcept;
/// The reasons recorded since the last take/print as "reason=n ..." text.
void format_reasons(char* out, usize size) noexcept;

/// RAII: adds the scope's duration to @p time when the profile is on.
class Scope {
public:
    explicit Scope(Time time) noexcept
        : Scope(time, enabled()) {}
    Scope(Time time, bool active) noexcept
        : m_time(time), m_start(active ? now_ns() : 0) {}
    ~Scope() {
        if (m_start != 0) add(m_time, now_ns() - m_start);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Time m_time;
    u64 m_start;
};

/// Scope backend attribution to dirty-window slots resolved on this thread.
class WindowResolveScope {
public:
    explicit WindowResolveScope(bool active) noexcept
        : m_changed(active && !s_active) {
        if (m_changed) s_active = true;
    }
    ~WindowResolveScope() {
        if (m_changed) s_active = false;
    }
    WindowResolveScope(const WindowResolveScope&) = delete;
    WindowResolveScope& operator=(const WindowResolveScope&) = delete;

    [[nodiscard]] static bool active() noexcept { return s_active; }
    /// A per-thread cumulative counter lets a native bind exclude residency
    /// work already timed separately, without timing either operation twice.
    [[nodiscard]] static u64 residency_ns() noexcept { return s_residency_ns; }
    static void add_residency_ns(u64 elapsed) noexcept { s_residency_ns += elapsed; }

private:
    static inline thread_local bool s_active{false};
    static inline thread_local u64 s_residency_ns{0};
    bool m_changed;
};

/// An operation inside a dirty resolve, net of Metal residency time that
/// has already been counted separately.
class WindowNativeSlotScope {
public:
    WindowNativeSlotScope(Time time, Counter calls) noexcept
        : m_time(time), m_calls(calls),
          m_start(WindowResolveScope::active() ? now_ns() : 0),
          m_residency_before(m_start != 0 ? WindowResolveScope::residency_ns() : 0) {}
    ~WindowNativeSlotScope() {
        if (m_start == 0) return;
        const u64 elapsed = now_ns() - m_start;
        const u64 residency = WindowResolveScope::residency_ns() - m_residency_before;
        add(m_time, elapsed > residency ? elapsed - residency : 0);
        add(m_calls);
    }
    WindowNativeSlotScope(const WindowNativeSlotScope&) = delete;
    WindowNativeSlotScope& operator=(const WindowNativeSlotScope&) = delete;

private:
    Time m_time;
    Counter m_calls;
    u64 m_start;
    u64 m_residency_before;
};

}  // namespace vitreo::graphics::frame_profile

namespace vitreo::graphics::frame_profile {

/// RAII: one CPU wait for @p reason (a string literal), timed when the
/// profile is on.
class WaitScope {
public:
    explicit WaitScope(const char* reason) noexcept
        : m_reason(reason), m_start(enabled() ? now_ns() : 0) {}
    ~WaitScope() {
        if (m_start != 0) note_wait(m_reason, now_ns() - m_start);
    }
    WaitScope(const WaitScope&) = delete;
    WaitScope& operator=(const WaitScope&) = delete;

private:
    const char* m_reason;
    u64 m_start;
};

}  // namespace vitreo::graphics::frame_profile
