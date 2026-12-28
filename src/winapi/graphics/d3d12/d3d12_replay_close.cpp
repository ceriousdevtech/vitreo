// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_replay_close.cpp
/// @brief Close-time translation (VITREO_D3D12_CLOSE_TRANSLATE=0 turns it off).
///
/// A list is translated from the moment it is closed, on a worker thread
/// (CloseTranslateWorkers: the application waits for its recording threads,
/// so Close itself only queues the list), with the capture the parallel replay uses (d3d12_replay_parallel.cpp);
/// ExecuteCommandLists then submits the captured operations in order, after
/// translating here a list no worker has begun and waiting for one a worker
/// has.
/// Learn (ID3D12CommandQueue::ExecuteCommandLists): a closed list may run
/// any number of times, on any queue of its type, before an earlier run has
/// finished. Almost every list runs once, so the first run takes the
/// operations; a list that runs again is translated once more, and that
/// translation (CloseTranslation::again) is submitted by copy from then on.
/// What the operations read is kept until the translation is destroyed (a
/// Reset makes a new Recording; an execution still waiting holds the old
/// one).
///
/// What execution may change after Close: the descriptors a table names
/// (Root Signature Version 1.0 and DESCRIPTORS_VOLATILE ranges). Heap
/// windows are read in place by the GPU, so the windows a list binds have
/// their dirty slots resolved again at execute. Sampler records are copied:
/// the list replays instead when their heap was written since the
/// translation began. So are the CBV/SRV/UAV records a shader without heap
/// windows binds slot by slot: the list replays when one of those slots holds
/// something else by then. A readback and every list the parallel replay
/// keeps serial stay with the replay.

#include "winapi/graphics/d3d12/d3d12_replay_internal.hpp"

#include "graphics/common/autorelease_scope.hpp"
#include "graphics/common/frame_profile.hpp"

#include "vitreo/wait_trace.hpp"
#include <algorithm>
#include <bit>
#include <condition_variable>
#include <deque>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

#include <pthread.h>

namespace vitreo::winapi::inline d3d12 {

namespace {

namespace fp = ::vitreo::graphics::frame_profile;

/// The close-fallback literal of a parallel_replay_eligible refusal.
[[nodiscard]] const char* close_fallback_reason(const char* serial) {
    static constexpr std::pair<std::string_view, const char*> kReasons[] = {
        {"serial-list:tessellation", "close-fallback:tessellation"},
        {"serial-list:mesh", "close-fallback:mesh"},
        {"serial-list:raster", "close-fallback:raster"},
        {"serial-list:stream-output", "close-fallback:stream-output"},
        {"serial-list:view-instancing", "close-fallback:view-instancing"},
        {"serial-list:query", "close-fallback:query"},
        {"serial-list:resolve-query", "close-fallback:resolve-query"},
        {"serial-list:predication", "close-fallback:predication"},
        {"serial-list:execute-indirect", "close-fallback:execute-indirect"},
        {"serial-list:suspend-resume", "close-fallback:suspend-resume"},
        {"serial-list:other-command", "close-fallback:other-command"},
    };
    for (const auto& [from, to] : kReasons) {
        if (serial != nullptr && from == serial) return to;
    }
    return "close-fallback:serial-list";
}

/// Make @p rr's memory free for a new translation: the GPU has finished
/// every submission of the translation that held it, or there was none.
void reclaim_close_resources(ReplayResources& rr) {
    rr.current.used = 0;
    rr.scratch_textures.clear();
    rr.scratch_heaps.clear();
    rr.transient_heaps.clear();
    rr.retired_sampler_records.clear();
    rr.drop_record_groups();
}

[[nodiscard]] std::unique_ptr<ReplayResources> take_close_resources(
    ::vitreo::graphics::GraphicsBackendDevice& backend, CloseTranslatePool& pool) {
    std::vector<std::unique_ptr<ReplayResources>> surplus;
    std::optional<std::unique_ptr<ReplayResources>> taken;
    {
        std::lock_guard lock(pool.mutex);
        taken = pool.idle.take(backend, [](const auto&) { return true; }, surplus);
    }
    if (!taken) return std::make_unique<ReplayResources>();
    reclaim_close_resources(**taken);
    return std::move(*taken);
}

}  // namespace

bool Frontend::close_translating() const {
    return !m_close_translate_off && switches::d3d12::d3d12_close_translate.enabled();
}

void CloseTranslatePool::give(std::unique_ptr<ReplayResources> resources, u64 generation) {
    std::lock_guard lock(mutex);
    for (auto& chunk : resources->retired) uploads.give(std::move(chunk), generation);
    resources->retired.clear();
    for (auto& chunk : resources->cull_index_retired) scratch.give(std::move(chunk), generation);
    resources->cull_index_retired.clear();
    if (resources->cull_index_current.heap) {
        scratch.give(std::move(resources->cull_index_current), generation);
        resources->cull_index_current = {};
    }
    idle.give(std::move(resources), generation);
}

ReplayResources::Chunk CloseTranslatePool::take_chunk(
    ::vitreo::graphics::GraphicsBackendDevice& backend,
    ReturnedByGeneration<ReplayResources::Chunk>& kept, u64 bytes) {
    std::vector<ReplayResources::Chunk> surplus;
    std::optional<ReplayResources::Chunk> taken;
    {
        std::lock_guard lock(mutex);
        taken = kept.take(backend, [bytes](const auto& chunk) { return chunk.heap->size() == bytes; },
                          surplus);
    }
    if (!taken) return {};
    taken->used = 0;
    return std::move(*taken);
}

void CloseTranslation::give_back_resources() {
    if (resources && pool) pool->give(std::move(resources), submitted.load(std::memory_order_acquire));
}

CloseTranslation::~CloseTranslation() {
    // Never submitted, and its operations go with it: nothing counts.
    if (submitted.load(std::memory_order_acquire) == 0) {
        for (const auto& counter : occlusion_counters) counter->retire_completed();
    }
    give_back_resources();
}

/// Threads that translate closed lists.
struct CloseTranslateWorkers {
    CloseTranslateWorkers(Frontend& frontend, unsigned count) : f(frontend) {
        for (unsigned i = 0; i < count; ++i) threads.emplace_back([this] { main(); });
    }
    ~CloseTranslateWorkers() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        wake.notify_all();
        for (std::thread& thread : threads) thread.join();
    }
    CloseTranslateWorkers(const CloseTranslateWorkers&) = delete;
    CloseTranslateWorkers& operator=(const CloseTranslateWorkers&) = delete;

    void add(std::shared_ptr<const Recording> recording) {
        {
            std::lock_guard lock(mutex);
            queue.push_back(std::move(recording));
        }
        wake.notify_one();
    }
    void drain() {
        std::unique_lock lock(mutex);
        idle.wait(lock, [&] { return queue.empty() && busy == 0; });
    }

private:
    void main() {
        // The submission thread waits for this work: its class (submission_main).
        (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        pthread_setname_np("vitreo-d3d12-translate");
        std::unique_lock lock(mutex);
        for (;;) {
            wake.wait(lock, [&] { return stopping || !queue.empty(); });
            if (stopping) return;
            std::shared_ptr<const Recording> recording = std::move(queue.front());
            queue.pop_front();
            ++busy;
            lock.unlock();
            {
                // What Metal autoreleases on a thread lives until a pool of
                // that thread ends: here with the job.
                const ::vitreo::graphics::AutoreleaseScope pool;
                // Reset before it ran, and nothing else holds it: no one will ask.
                if (recording.use_count() > 1) {
                    // The compiles its pipelines wait for end without any lock.
                    for (const auto& build : recording->pending_builds) f.wait_for_build(*build);
                    // The frontend lock comes before the claim: who waits for a
                    // claimed job may hold the lock shared itself, and an
                    // exclusive caller in between would stop this thread there.
                    FrontendLock held(f, FrontendRwLock::Mode::Shared);
                    (void)f.finish_close_job(recording, false);
                }
                recording.reset();
            }
            lock.lock();
            --busy;
            if (busy == 0 && queue.empty()) idle.notify_all();
        }
    }

    Frontend& f;
    std::mutex mutex;
    diagnostics::wait_trace::Condition<std::condition_variable> wake{
        diagnostics::wait_trace::Kind::D3d12Queue};
    diagnostics::wait_trace::Condition<std::condition_variable> idle{
        diagnostics::wait_trace::Kind::D3d12Queue};
    std::deque<std::shared_ptr<const Recording>> queue;
    unsigned busy{0};
    bool stopping{false};
    std::vector<std::thread> threads;
};

void Frontend::close_translate(const std::shared_ptr<Recording>& recording) {
    std::call_once(m_close_workers_once, [this] {
        const unsigned cores = std::max(2u, std::thread::hardware_concurrency());
        m_close_workers =
            std::make_shared<CloseTranslateWorkers>(*this, std::clamp(cores / 3u, 2u, 6u));
    });
    recording->translated = std::make_shared<CloseJob>();
    m_close_workers->add(recording);
}

void Frontend::drain_close_translations() {
    if (m_close_workers) m_close_workers->drain();
}

void Frontend::wait_for_build(DeferredPipelineBuild& build) {
    if (build.finished.load(std::memory_order_acquire) || !m_build_pool.running()) return;
    const BuildPool::FrameWaits waits(m_build_pool);
    std::unique_lock lock(build.mutex);
    build.wait_done(lock);
}

CloseTranslation* Frontend::finish_close_job(const std::shared_ptr<const Recording>& recording,
                                             bool wait) {
    CloseJob& job = *recording->translated;
    std::unique_lock lock(job.mutex);
    if (job.state == CloseJob::State::Queued) {
        job.state = CloseJob::State::Running;
        lock.unlock();
        auto result = make_close_translation(recording);
        if (result) {
            m_close_translated.fetch_add(1, std::memory_order_relaxed);
            if (fp::enabled()) [[unlikely]] {
                fp::note_internal(wait ? "close-translated-at-execute" : "close-translated");
            }
        }
        lock.lock();
        job.result = std::move(result);
        job.state = CloseJob::State::Done;
        job.done.notify_all();
    } else if (wait && job.state != CloseJob::State::Done) {
        const fp::Scope waiting(fp::Time::ReplayWait);
        job.done.wait(lock, [&] { return job.state == CloseJob::State::Done; });
    }
    return job.result.get();
}

std::shared_ptr<CloseTranslation> Frontend::make_close_translation(
    const std::shared_ptr<const Recording>& recording) {
    const auto fall_back = [this](const char* reason) -> std::shared_ptr<CloseTranslation> {
        m_close_fallbacks.fetch_add(1, std::memory_order_relaxed);
        if (fp::enabled()) [[unlikely]] fp::note_internal(reason);
        return nullptr;
    };
    if (m_stage_capturing) return fall_back("close-fallback:stage-capture");
    if (!m_backend.supports_command_lists()) return fall_back("close-fallback:backend");
    const char* serial = nullptr;
    if (!parallel_replay_eligible(*recording, nullptr, nullptr, &serial)) {
        return fall_back(close_fallback_reason(serial));
    }
    // Windows compiles a pipeline at creation: the wait belongs to the
    // recording thread, not to ExecuteCommandLists.
    wait_for_list_builds({recording});
    std::call_once(m_close_translate_once,
                   [this] { m_close_translate_pool = std::make_shared<CloseTranslatePool>(); });
    auto translation = std::make_shared<CloseTranslation>();
    translation->pool = m_close_translate_pool;
    translation->resources = take_close_resources(m_backend, *translation->pool);
    translation->list = m_backend.create_command_list();
    if (!translation->list) return fall_back("close-fallback:backend");
    // Before any record is read: a write after this is seen at execute.
    for (const Command& command : recording->commands) {
        const auto* set = std::get_if<cmd::SetDescriptorHeaps>(&command);
        if (set == nullptr) continue;
        for (u32 i = 0; i < 2; ++i) {
            const auto* heap = set->heaps[i] != 0
                ? find_serial<DescriptorHeap>(set->heaps[i], set->serials[i], Kind::DescriptorHeap)
                : nullptr;
            auto& heaps = translation->sampler_heaps;
            if (heap == nullptr || heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ||
                std::any_of(heaps.begin(), heaps.end(),
                            [heap](const auto& s) { return s.object == heap; })) {
                continue;
            }
            heaps.push_back({heap->address, heap->serial, heap->watch(), heap});
        }
    }
    bool abort = false;
    {
        ::vitreo::graphics::BackendCommandListCapture capture(translation->list.get());
        if (!capture.active()) return fall_back("close-fallback:backend");
        fp::CounterCapture counting(translation->counters);
        t_parallel_replay_abort = &abort;
        replay_list_close(*translation, *recording);
        t_parallel_replay_abort = nullptr;
    }
    if (abort) {
        return fall_back(translation->refusal != nullptr ? translation->refusal
                                                         : "close-fallback:readback");
    }
    // The views the operations read go to the window here, not on the thread
    // that submits the lists. In D3D12 a view is in its heap once the call
    // that writes it returns, so work submitted before reads none of these
    // slots; the submission resolves what is written to them after this.
    if (!translation->windows.empty()) {
        Replayer replayer(*this, *translation->resources, *translation);
        for (auto& window : translation->windows) {
            window.order_reach();
            auto* heap = find_serial<DescriptorHeap>(window.heap, window.serial, Kind::DescriptorHeap);
            if (heap == nullptr || !replayer.sync_close_window(*heap, window)) {
                return fall_back("close-fallback:window-regions");
            }
        }
    }
    if (!translation->list->close()) return fall_back("close-fallback:backend");
    (void)translation->list->join_passes();
    return translation;
}

namespace {
/// The two records describe the same view.
[[nodiscard]] bool same_record(const Descriptor& a, const Descriptor& b) {
    return a.type == b.type && a.default_view == b.default_view &&
           a.dimension == b.dimension && a.format == b.format && a.resource == b.resource &&
           a.resource_serial == b.resource_serial && a.counter == b.counter &&
           a.counter_serial == b.counter_serial && a.counter_offset == b.counter_offset &&
           a.component_mapping == b.component_mapping && a.flags == b.flags &&
           a.first_element == b.first_element && a.num_elements == b.num_elements &&
           a.structure_stride == b.structure_stride &&
           a.most_detailed_mip == b.most_detailed_mip && a.mip_levels == b.mip_levels &&
           a.first_slice == b.first_slice && a.array_size == b.array_size &&
           a.plane_slice == b.plane_slice &&
           std::bit_cast<u32>(a.min_lod) == std::bit_cast<u32>(b.min_lod);
}
}  // namespace

bool Frontend::copied_records_current(CloseTranslation& translation) {
    ReplayResources& rr = *translation.resources;
    DescriptorHeap* heap = nullptr;
    for (usize index = 0; index < rr.record_groups_used; ++index) {
        auto& group = *rr.record_groups[index];
        if (heap == nullptr || heap->address != group.heap || heap->serial != group.serial) {
            heap = find_serial<DescriptorHeap>(group.heap, group.serial, Kind::DescriptorHeap);
            if (heap == nullptr) return false;
        }
        const u32 writes = group.from->writes.load(std::memory_order_acquire);
        if (writes == group.writes) continue;
        group.from->hold(group.taken);
        bool same = true;
        for (u64 left = group.taken; left != 0 && same; left &= left - 1u) {
            const usize at = static_cast<usize>(std::countr_zero(left));
            same = same_record(group.records[at], heap->records[group.first + at]);
        }
        group.from->release(group.taken);
        if (!same) return false;
        group.writes = writes;
    }
    return true;
}

bool Frontend::submit_translated(CloseTranslation& translation, bool keep) {
    const auto stale = [this](const char* reason) {
        m_close_stale.fetch_add(1, std::memory_order_relaxed);
        if (fp::enabled()) [[unlikely]] fp::note_internal(reason);
        return false;
    };
    if (m_stage_capturing) return stale("close-stale:stage-capture");
    // Nothing orders its scratch against the lists of the other stream.
    if (translation.shared_scratch && m_independent_work) return stale("close-stale:own-stream");
    std::optional<fp::Scope> phase(std::in_place, fp::Time::ReplayWindows);
    for (const auto& samplers : translation.sampler_heaps) {
        const auto* heap =
            find_serial<DescriptorHeap>(samplers.heap, samplers.serial, Kind::DescriptorHeap);
        if (heap == nullptr || !heap->unchanged_since(samplers.generation)) {
            return stale("close-stale:sampler-heap");
        }
    }
    // Learn (DESCRIPTORS_VOLATILE): the views may have changed since Close.
    // Other lists' slots stay as they are: threads write those of later lists
    // all the time.
    const DescriptorHeap* views = nullptr;
    for (const auto& run : translation.plain_alpha) {
        if (views == nullptr || views->address != run.heap || views->serial != run.serial) {
            views = find_serial<DescriptorHeap>(run.heap, run.serial, Kind::DescriptorHeap);
            if (views == nullptr) return stale("close-stale:window");
        }
        if (run.count == 0u ? views->misplaced_alpha_count.load(std::memory_order_relaxed) != 0u
                            : views->misplaces_alpha_in(run.first, run.count)) {
            return stale("close-stale:border-alpha");
        }
    }
    if (!copied_records_current(translation)) return stale("close-stale:table-record");
    if (!translation.windows.empty()) {
        if (!m_replay) m_replay = std::make_shared<ReplayResources>();
        Replayer replayer(*this, *m_replay);
        for (const auto& window : translation.windows) {
            auto* heap = find_serial<DescriptorHeap>(window.heap, window.serial,
                                                     Kind::DescriptorHeap);
            if (heap == nullptr) return stale("close-stale:window");
            if (std::any_of(window.textured.begin(), window.textured.end(), [heap](u32 view) {
                    return heap->untextured_at(view / 4u, view % 4u);
                })) {
                return stale("close-stale:typed-view");
            }
            for (const HeapWindowRange& range : window.array_reach) {
                heap->reach_array_views(range.begin, range.end);
            }
            if (!replayer.sync_close_window(*heap, window)) return stale("close-stale:window");
        }
    }
    if (!translation.reach.empty()) {
        if (!m_replay) m_replay = std::make_shared<ReplayResources>();
        Replayer(*this, *m_replay).reach_again(translation);
    }
    for (const auto& [address, serial] : translation.readback_writes) {
        const Resource* r = find_serial<Resource>(address, serial, Kind::Resource);
        if (r != nullptr) order_after_resolves(r->buffer());
    }
    phase.emplace(fp::Time::ReplaySubmit);
    if (!(keep ? m_backend.submit_command_list(translation.list.get())
               : m_backend.submit_command_list_once(translation.list.get()))) {
        return stale("close-stale:submit");
    }
    // Known only now: another thread can submit the stream just before the
    // operations join it, and they run one generation later then. Never 0,
    // which means not submitted: a list without operations left none.
    const u64 generation = std::max<u64>(m_backend.last_recorded_generation(), 1u);
    for (const auto& counter : translation.occlusion_counters) counter->list_submitted();
    for (const auto& op : translation.query_ops) {
        if (op.kind == CloseTranslation::QueryOp::Kind::Resolve) {
            defer_resolve(op.resolve);
            continue;
        }
        QueryHeap* heap = find_serial<QueryHeap>(op.heap, op.serial, Kind::QueryHeap);
        if (heap == nullptr || op.index >= heap->slots.size()) continue;
        auto& slot = heap->slots[op.index];
        slot.timestamp = op.timestamp;
        if (op.timestamp == nullptr) slot.occlusion = op.occlusion;
    }
    // Nothing recorded so far lands in a later generation than this.
    for (const auto& resolved : translation.lowered_feedback) {
        add_lowered_feedback(resolved, m_backend.recording_generation());
    }
    if (!translation.lowered_small.empty()) return_lowered_small(translation.lowered_small);
    translation.counters.apply();
    u64 seen = translation.submitted.load(std::memory_order_relaxed);
    while (seen < generation &&
           !translation.submitted.compare_exchange_weak(seen, generation,
                                                        std::memory_order_acq_rel)) {
    }
    return true;
}

bool Frontend::run_translated(const std::shared_ptr<const Recording>& recording) {
    CloseTranslation* const translation = finish_close_job(recording, true);
    if (translation == nullptr) return false;
    CloseTranslation& first = *translation;
    std::lock_guard hold(first.run_mutex);
    if (!first.ran) {
        // A refused submission leaves the operations where they are.
        first.ran = submit_translated(first, false);
        // The list lives until the program resets it, and programs keep
        // thousands: held that long, the scratch of its draws adds up to more
        // memory than the program's own.
        if (first.ran) first.give_back_resources();
        return first.ran;
    }
    // Its timestamps are one run's: each run ends the queries again.
    if (!first.query_ops.empty() || first.once) return false;
    if (!first.again && !first.again_refused) {
        first.again = make_close_translation(recording);
        first.again_refused = !first.again;
    }
    return first.again && submit_translated(*first.again, true);
}

void Frontend::execute_translated(CommandQueue& queue,
                                  const std::vector<std::shared_ptr<const Recording>>& lists,
                                  u64* early_flush_ns) {
    const bool stream = lists.size() == 1 && !m_stage_capturing;
    for (const auto& recording : lists) {
        if (recording->translated && run_translated(recording)) continue;
        const fp::Scope serial(fp::Time::ReplaySerial);
        replay_list(queue, *recording, stream ? early_flush_ns : nullptr);
    }
}

}  // namespace vitreo::winapi::inline d3d12
