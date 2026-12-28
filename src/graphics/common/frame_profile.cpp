// SPDX-License-Identifier: LGPL-2.1-only

/// @file frame_profile.cpp
/// @brief VITREO_D3D12_PROFILE: one line a second of per-frame averages.

#include "graphics/common/graphics_core_switches.hpp"
#include "graphics/common/frame_profile.hpp"
#include "graphics/common/gpu_busy.hpp"

#include <mach/mach.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace vitreo::graphics::frame_profile {
namespace {

std::atomic<int> g_enabled{-1};

constexpr usize kTimes = static_cast<usize>(Time::Count);
constexpr usize kCounters = static_cast<usize>(Counter::Count);
constexpr usize kReasons = 48;

/// Times and counters are kept in parts, a thread adding to its own: a dozen
/// recording threads that added to the same few words for every call spent
/// more on them than on the call, and that is what the profile then showed.
struct alignas(128) Part {
    std::array<std::atomic<u64>, kTimes> times{};
    std::array<std::atomic<u64>, kCounters> counters{};
};
constexpr u32 kParts = 32;
constinit std::array<Part, kParts> g_parts{};
constinit std::atomic<u32> g_next_part{0};

struct Thread {
    CounterRecord* record{nullptr};
    Part* part{nullptr};
};
constinit thread_local Thread t_thread{};

Part& part_of(Thread& thread) noexcept {
    if (thread.part == nullptr) [[unlikely]] {
        thread.part = &g_parts[g_next_part.fetch_add(1, std::memory_order_relaxed) % kParts];
    }
    return *thread.part;
}

/// One reason table: a fixed array claimed slot by slot with a CAS on the
/// label pointer, so recording never allocates or locks.
struct ReasonTable {
    std::array<std::atomic<const char*>, kReasons> label{};
    std::array<std::atomic<u64>, kReasons> count{};
    std::array<std::atomic<u64>, kReasons> ns{};
    std::atomic<u64> overflow{0};

    void note(const char* reason, u64 time) noexcept {
        for (usize i = 0; i < kReasons; ++i) {
            const char* seen = label[i].load(std::memory_order_acquire);
            if (seen == nullptr) {
                const char* expected = nullptr;
                if (label[i].compare_exchange_strong(expected, reason,
                                                     std::memory_order_acq_rel)) {
                    seen = reason;
                } else {
                    seen = expected;
                }
            }
            if (seen == reason) {
                count[i].fetch_add(1, std::memory_order_relaxed);
                ns[i].fetch_add(time, std::memory_order_relaxed);
                return;
            }
        }
        overflow.fetch_add(1, std::memory_order_relaxed);
    }

    /// "label=n" (or "label=n/ms") for each reason, heaviest first; resets.
    void format(char* out, usize size, bool with_time, double frames) noexcept {
        struct Row {
            const char* label;
            u64 count;
            u64 ns;
        };
        std::array<Row, kReasons> rows{};
        usize n = 0;
        for (usize i = 0; i < kReasons; ++i) {
            const char* l = label[i].load(std::memory_order_acquire);
            if (l == nullptr) continue;
            const u64 c = count[i].exchange(0, std::memory_order_relaxed);
            const u64 t = ns[i].exchange(0, std::memory_order_relaxed);
            if (c == 0) continue;
            rows[n++] = {l, c, t};
        }
        std::sort(rows.begin(), rows.begin() + static_cast<long>(n),
                  [&](const Row& a, const Row& b) {
                      return with_time ? a.ns > b.ns : a.count > b.count;
                  });
        usize at = 0;
        if (size != 0) out[0] = '\0';
        const double per = frames > 0.0 ? frames : 1.0;
        for (usize i = 0; i < n && at + 1 < size; ++i) {
            const int wrote =
                with_time
                    ? std::snprintf(out + at, size - at, "%s%s=%.1f/%.2fms",
                                    i == 0 ? "" : " ", rows[i].label,
                                    static_cast<double>(rows[i].count) / per,
                                    static_cast<double>(rows[i].ns) / 1e6 / per)
                    : std::snprintf(out + at, size - at, "%s%s=%.1f",
                                    i == 0 ? "" : " ", rows[i].label,
                                    static_cast<double>(rows[i].count) / per);
            if (wrote < 0) break;
            at = std::min(size - 1, at + static_cast<usize>(wrote));
        }
        const u64 lost = overflow.exchange(0, std::memory_order_relaxed);
        if (lost != 0 && at + 1 < size) {
            std::snprintf(out + at, size - at, " (other=%llu)",
                          static_cast<unsigned long long>(lost));
        }
    }
};

struct State {
    ReasonTable breaks;
    ReasonTable waits;
    ReasonTable internal;
    ReasonTable exclusive_apis;
    std::atomic<u64> frames{0};
    std::atomic<u64> worst_frame_ns{0};
    std::atomic<u64> last_frame_ns{0};
    std::mutex print_mutex;
    u64 last_print_ns{0};
};

State& state() {
    static State s;
    return s;
}

}  // namespace

bool enabled() noexcept {
    int value = g_enabled.load(std::memory_order_relaxed);
    if (value < 0) [[unlikely]] {
        value = switches::graphics_core::d3d12_profile.enabled() ? 1 : 0;
        g_enabled.store(value, std::memory_order_relaxed);
        if (value != 0) set_gpu_busy_wanted(true);
    }
    return value != 0;
}

void set_enabled_for_testing(bool on) noexcept {
    g_enabled.store(on ? 1 : 0, std::memory_order_relaxed);
    if (on) set_gpu_busy_wanted(true);
}

void add(Time time, u64 ns) noexcept {
    part_of(t_thread).times[static_cast<usize>(time)].fetch_add(ns, std::memory_order_relaxed);
}

void add(Counter counter, u64 amount) noexcept {
    Thread& thread = t_thread;
    if (thread.record != nullptr) [[unlikely]] {
        thread.record->counters[static_cast<usize>(counter)] += amount;
        return;
    }
    part_of(thread).counters[static_cast<usize>(counter)].fetch_add(
        amount, std::memory_order_relaxed);
}

void CounterRecord::apply() const noexcept {
    if (!enabled()) return;
    Part& part = part_of(t_thread);
    for (usize i = 0; i < kCounters; ++i) {
        if (counters[i] != 0) part.counters[i].fetch_add(counters[i], std::memory_order_relaxed);
    }
    for (const char* reason : internal) state().internal.note(reason, 0);
}

CounterCapture::CounterCapture(CounterRecord& record) noexcept : m_previous(t_thread.record) {
    t_thread.record = &record;
}

CounterCapture::~CounterCapture() { t_thread.record = m_previous; }

void note_break(const char* reason) noexcept {
    if (!enabled()) return;
    state().breaks.note(reason, 0);
}

void note_internal(const char* reason) noexcept {
    if (!enabled()) return;
    if (CounterRecord* const record = t_thread.record; record != nullptr) [[unlikely]] {
        record->internal.push_back(reason);
        return;
    }
    state().internal.note(reason, 0);
}

void note_wait(const char* reason, u64 ns) noexcept {
    if (!enabled()) return;
    state().waits.note(reason, ns);
    add(Time::CpuWait, ns);
}

void note_exclusive_api(const char* reason, u64 ns) noexcept {
    if (!enabled()) return;
    state().exclusive_apis.note(reason, ns);
}

Snapshot take() noexcept {
    Snapshot out{};
    for (Part& part : g_parts) {
        for (usize i = 0; i < kTimes; ++i) {
            out.times[i] += part.times[i].exchange(0, std::memory_order_relaxed);
        }
        for (usize i = 0; i < kCounters; ++i) {
            out.counters[i] += part.counters[i].exchange(0, std::memory_order_relaxed);
        }
    }
    out.frames = state().frames.exchange(0, std::memory_order_relaxed);
    return out;
}

void format_reasons(char* out, usize size) noexcept {
    if (size == 0) return;
    char breaks[2048];
    char waits[2048];
    char internal[2048];
    state().breaks.format(breaks, sizeof(breaks), false, 1.0);
    state().waits.format(waits, sizeof(waits), true, 1.0);
    state().internal.format(internal, sizeof(internal), false, 1.0);
    std::snprintf(out, size, "breaks{%s} waits{%s} internal{%s}", breaks, waits, internal);
}

namespace {
struct LiveGauge {
    std::atomic<const char*> name{nullptr};
    std::atomic<i64> value{0};
};
LiveGauge g_live[16];
}  // namespace

void adjust_live(const char* name, i64 delta) noexcept {
    if (!enabled()) return;
    for (LiveGauge& gauge : g_live) {
        const char* current = gauge.name.load(std::memory_order_acquire);
        if (current == nullptr) {
            const char* expected = nullptr;
            if (!gauge.name.compare_exchange_strong(expected, name,
                                                    std::memory_order_acq_rel) &&
                expected != name) {
                continue;
            }
            current = name;
        }
        if (current == name) {
            gauge.value.fetch_add(delta, std::memory_order_relaxed);
            return;
        }
    }
}

void tick() noexcept {
    if (!enabled()) return;
    State& s = state();
    const u64 now = now_ns();
    const u64 last = s.last_frame_ns.exchange(now, std::memory_order_relaxed);
    if (last != 0) {
        const u64 interval = now - last;
        u64 worst = s.worst_frame_ns.load(std::memory_order_relaxed);
        while (interval > worst &&
               !s.worst_frame_ns.compare_exchange_weak(worst, interval,
                                                      std::memory_order_relaxed)) {
        }
    }
    s.frames.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock lock(s.print_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    if (s.last_print_ns == 0) {
        s.last_print_ns = now;
        return;
    }
    const u64 elapsed = now - s.last_print_ns;
    if (elapsed < 1'000'000'000ull) return;
    s.last_print_ns = now;
    const Snapshot snap = take();
    const u64 worst = s.worst_frame_ns.exchange(0, std::memory_order_relaxed);
    const double frames = snap.frames > 0 ? static_cast<double>(snap.frames) : 1.0;
    const auto ms = [&](Time t) {
        return static_cast<double>(snap.times[static_cast<usize>(t)]) / 1e6 / frames;
    };
    const auto per = [&](Counter c) {
        return static_cast<double>(snap.counters[static_cast<usize>(c)]) / frames;
    };
    const RecentGpuBusy gpu = recent_gpu_busy(gpu_busy_clock_s());
    const double seconds = static_cast<double>(elapsed) / 1e9;
    char breaks[1536];
    char waits[1536];
    char internal[1536];
    char exclusive_apis[1536];
    s.breaks.format(breaks, sizeof(breaks), false, frames);
    s.waits.format(waits, sizeof(waits), true, frames);
    s.internal.format(internal, sizeof(internal), false, frames);
    s.exclusive_apis.format(exclusive_apis, sizeof(exclusive_apis), true, frames);
    const u64 executes = snap.counters[static_cast<usize>(Counter::Executes)];
    char live[512];
    usize live_len = 0;
    live[0] = 0;
    {
        // The process's physical footprint (what Activity Monitor and the
        // memory floor see), beside the gauges that should explain it.
        task_vm_info_data_t vm{};
        mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_VM_INFO,
                      reinterpret_cast<task_info_t>(&vm), &count) == KERN_SUCCESS) {
            const int n = std::snprintf(live, sizeof(live), "footprint-MB=%llu",
                                        static_cast<unsigned long long>(
                                            vm.phys_footprint >> 20));
            if (n > 0) live_len = static_cast<usize>(n);
        }
    }
    for (const LiveGauge& gauge : g_live) {
        const char* name = gauge.name.load(std::memory_order_acquire);
        if (name == nullptr || live_len >= sizeof(live)) continue;
        const int n = std::snprintf(live + live_len, sizeof(live) - live_len, "%s%s=%lld",
                                    live_len == 0 ? "" : " ", name,
                                    static_cast<long long>(gauge.value.load(
                                        std::memory_order_relaxed)));
        if (n > 0) live_len += static_cast<usize>(n);
    }
    std::fprintf(
        stderr,
        "[d3d12-profile] fps=%.1f frame=%.2fms worst=%.1fms gpu=%.1fms/s "
        "api{rec=%.2f exec=%.2f present=%.2f sync=%.2f pso=%.2f res=%.2f "
        "other=%.2f calls=%.0f} lock{wait=%.2fms contended=%.0f} "
        "replay{%.2fms lists=%.1f execs=%.1f max-per-exec=%.2fms flush=%.2fms "
        "wait=%.2fms windows=%.2fms submit=%.2fms serial=%.2fms} "
        "draws=%.0f disp=%.0f encode{%.2fms draws=%.0f disp=%.0f render=%.1f "
        "compute=%.1f blit=%.1f begun=%.1f merged=%.1f} breaks{%s} "
        "waits{%.2fms %s} variants{%.1f %.2fms} window{syncs=%.0f resolves=%.0f} view-memo=%.0f parallel{lists=%.0f aborts=%.0f} "
        "stage{window=%.0f lowered=%.0f flat=%.0f} slots-lowered{view=%.0f sampler=%.0f} "
        "whole-recorded=%.0f rab=%.0f late=%.0f root-va-misses=%.0f write-bytes=%.0f "
        "cbv-size=%.0f residency=%.0f upload{%.1fKB chunks=%.2f} "
        "present-wait=%.2fms internal{%s} exclusive-api{%s} live{%s} "
        "window-cost{snapshot=%.3fms resolve=%.3fms tiled=%.0f direct-unknown=%.0f "
        "full=%.0f suffix=%.0f bounded=%.0f} closed-compute=%.0f "
        "dispatch-cost{upload=%.3fms assemble=%.3fms publish=%.3fms "
        "construct=%.3fms record=%.3fms} "
        "publish-cost{slab=%.3fms retain=%.3fms other=%.3fms} "
        "window-param-hits=%.0f compute-slab-slices=%.0f "
        "dispatch-upload-bytes{window=%.0f view-size=%.0f cbv-limit=%.0f null=%.0f "
        "typed-bias=%.0f root=%.0f sampler=%.0f tiled=%.0f} cbv-payload-hits=%.0f "
        "window-residency{scalar=%.3fms batch=%.3fms other=%.3fms "
        "scalar-calls=%.0f batch-calls=%.0f batch-slots=%.0f} "
        "window-buffer-base{hits=%.0f queries=%.0f fast-writes=%.0f typed-fast-writes=%.0f} "
        "window-typed-raw{address=%.3fms decode=%.3fms address-calls=%.0f decode-calls=%.0f} "
        "window-write{typed-side=%.3fms ordinary-buffer=%.3fms typed-side-writes=%.0f "
        "ordinary-buffer-calls=%.0f ordinary-side=%.3fms native-clear=%.3fms "
        "ordinary-side-writes=%.0f native-clear-calls=%.0f} "
        "window-preinstall{resource=%.3fms cbv-va=%.3fms raw-offset=%.3fms "
        "resource-calls=%.0f cbv-va-calls=%.0f raw-offset-calls=%.0f cbv-va-hits=%.0f} "
        "window-bind-view{route=%.3fms lookup=%.3fms calls=%.0f lookup-calls=%.0f} "
        "window-prepared{build=%.3fms publish=%.3fms runs=%.0f slots=%.0f publishes=%.0f "
        "fast-slots=%.0f} window-literal-table-segments=%.0f "
        "index-clamp{dispatches=%.0f records=%.0f backing-bytes=%.0f issued-bytes=%.0f hits=%.0f}\n",
        static_cast<double>(snap.frames) / seconds, seconds * 1e3 / frames,
        static_cast<double>(worst) / 1e6, gpu.busy_ms, ms(Time::ApiRecord),
        ms(Time::ApiExecute), ms(Time::ApiPresent), ms(Time::ApiSync),
        ms(Time::ApiPso), ms(Time::ApiResource), ms(Time::ApiOther),
        per(Counter::ApiCalls), ms(Time::LockWait), per(Counter::LockContended),
        ms(Time::Replay), per(Counter::ListsReplayed), per(Counter::Executes),
        executes != 0 ? static_cast<double>(snap.times[static_cast<usize>(Time::Replay)]) /
                            1e6 / static_cast<double>(executes)
                      : 0.0,
        ms(Time::BackendFlush), ms(Time::ReplayWait), ms(Time::ReplayWindows),
        ms(Time::ReplaySubmit), ms(Time::ReplaySerial),
        per(Counter::Draws), per(Counter::Dispatches),
        ms(Time::Encode), per(Counter::EncodedDraws),
        per(Counter::EncodedDispatches), per(Counter::RenderEncoders),
        per(Counter::ComputeEncoders), per(Counter::BlitEncoders),
        per(Counter::PassesBegun), per(Counter::PassesMerged), breaks,
        ms(Time::CpuWait), waits, per(Counter::VariantCompiles),
        ms(Time::VariantCompile), per(Counter::WindowSyncs),
        per(Counter::WindowResolves), per(Counter::ViewMemoHits),
        per(Counter::ParallelReplayLists), per(Counter::ParallelReplayAborts),
        per(Counter::StageWindowDraws), per(Counter::StageLoweredDraws),
        per(Counter::StageFlatDraws), per(Counter::ViewSlotsLowered),
        per(Counter::SamplerSlotsLowered), per(Counter::WholeRecordedDraws),
        per(Counter::RabUploads), per(Counter::LateResolves),
        per(Counter::RootVaMemoMisses), per(Counter::DescriptorWriteBytes),
        per(Counter::RootCbvSizeScans), per(Counter::ResidencyDecls),
        static_cast<double>(snap.counters[static_cast<usize>(Counter::UploadBytes)]) /
            1024.0 / frames,
        per(Counter::UploadChunks), ms(Time::PresentWait), internal, exclusive_apis, live,
        ms(Time::WindowSnapshot), ms(Time::WindowResolve), per(Counter::WindowResolvesTiled),
        per(Counter::WindowResolvesDirectUnknown), per(Counter::WindowResolvesFull),
        per(Counter::WindowResolvesSuffix), per(Counter::WindowResolvesBounded),
        per(Counter::ClosedComputeBindingHits), ms(Time::DispatchUpload),
        ms(Time::DispatchAssemble), ms(Time::DispatchPublish),
        std::max(0.0, ms(Time::DispatchAssemble) - ms(Time::DispatchPublish) -
                          ms(Time::DispatchRecord)),
        ms(Time::DispatchRecord), ms(Time::DispatchPublishSlab),
        ms(Time::DispatchPublishRetain),
        std::max(0.0, ms(Time::DispatchPublish) - ms(Time::DispatchPublishSlab) -
                          ms(Time::DispatchPublishRetain)),
        per(Counter::WindowParamUploadHits), per(Counter::DispatchPublishSlabSlices),
        per(Counter::DispatchUploadWindowParamsBytes), per(Counter::DispatchUploadViewSizesBytes),
        per(Counter::DispatchUploadCbvLimitsBytes), per(Counter::DispatchUploadNullFlagsBytes),
        per(Counter::DispatchUploadTypedBiasBytes), per(Counter::DispatchUploadRootConstantsBytes),
        per(Counter::DispatchUploadSamplerRecordsBytes), per(Counter::DispatchUploadTiledResidencyBytes),
        per(Counter::CbvPayloadUploadHits),
        ms(Time::WindowResidencyScalar), ms(Time::WindowResidencyBatch),
        std::max(0.0, ms(Time::WindowResolve) - ms(Time::WindowResidencyScalar) -
                          ms(Time::WindowResidencyBatch)),
        per(Counter::WindowResidencyScalarCalls), per(Counter::WindowResidencyBatchCalls),
        per(Counter::WindowResidencyBatchSlots), per(Counter::WindowBufferBaseHits),
        per(Counter::WindowBufferBaseQueries), per(Counter::WindowBufferWordFastWrites),
        per(Counter::WindowTypedBufferWordFastWrites),
        ms(Time::WindowTypedRawAddress),
        ms(Time::WindowTypedRawDecode), per(Counter::WindowTypedRawAddressCalls),
        per(Counter::WindowTypedRawDecodeCalls), ms(Time::WindowTypedRawSide),
        ms(Time::WindowOrdinaryBufferInstall), per(Counter::WindowTypedRawSideWrites),
        per(Counter::WindowOrdinaryBufferInstallCalls), ms(Time::WindowOrdinarySide),
        ms(Time::WindowNativeSlotClear), per(Counter::WindowOrdinarySideWrites),
        per(Counter::WindowNativeSlotClearCalls), ms(Time::WindowOrdinaryResourceLookup),
        ms(Time::WindowCbvVaResolve), ms(Time::WindowRawAddressResolve),
        per(Counter::WindowOrdinaryResourceLookupCalls), per(Counter::WindowCbvVaResolveCalls),
        per(Counter::WindowRawAddressResolveCalls), per(Counter::WindowCbvVaMemoHits),
        ms(Time::WindowBindViewRouting), ms(Time::WindowBindViewResourceLookup),
        per(Counter::WindowBindViewCalls), per(Counter::WindowBindViewResourceLookupCalls),
        ms(Time::WindowPreparedRunBuild), ms(Time::WindowPreparedPublish),
        per(Counter::WindowPreparedRunBuildCalls), per(Counter::WindowPreparedRunSlots),
        per(Counter::WindowPreparedPublishCalls), per(Counter::WindowPreparedFastPublishSlots),
        per(Counter::WindowLiteralTableSegments), per(Counter::IndexClampDispatches),
        per(Counter::IndexClampRecords), per(Counter::IndexClampBackingBytes),
        per(Counter::IndexClampIssuedBytes), per(Counter::IndexClampCacheHits));
}

}  // namespace vitreo::graphics::frame_profile
