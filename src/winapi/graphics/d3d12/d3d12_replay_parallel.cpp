// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_replay_parallel.cpp
/// @brief Parallel replay of one ExecuteCommandLists call's lists.
///
/// Learn (ID3D12CommandQueue::ExecuteCommandLists): the lists execute in
/// order, as if one list. Their replay into backend operations does not have
/// to run in order: each list starts from the default state (Learn,
/// "Command list state": no state is inherited across lists), and what one
/// list's replay leaves behind for the next is only its operations. So each
/// list is replayed on a worker thread, its operations captured into a
/// backend list (BackendCommandList::begin_capture), and the submitter
/// submits the captured lists in call order (submit_command_list). The
/// submitter keeps the frontend and replay locks through the whole call:
/// workers read the object tables it holds still, and run no guest code.
///
/// What a worker replays with is its own (ReplayResources: descriptor tables,
/// memos, the root-constant ring), except the heap windows (one replay thread
/// at a time syncs a heap: DescriptorHeap::window_replay_mutex) and pipeline
/// variants (Frontend::variant_mutex). A list that waits for the GPU (a
/// readback), keeps state across lists (a suspended render pass, stream
/// output, predication) or draws through a lowered stage replays serially.

#include "winapi/graphics/d3d12/d3d12_replay_internal.hpp"

#include "graphics/common/autorelease_scope.hpp"
#include "graphics/common/frame_profile.hpp"

#include "vitreo/wait_trace.hpp"
#include <algorithm>
#include <cstdio>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace vitreo::winapi::inline d3d12 {

struct ParallelReplay {
    explicit ParallelReplay(Frontend& frontend, unsigned workers) : f(frontend) {
        resources.resize(workers);
        for (auto& r : resources) r = std::make_unique<ReplayResources>();
        for (unsigned i = 1; i < workers; ++i) {
            threads.emplace_back([this, i] { worker_main(i); });
        }
    }
    ~ParallelReplay() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        wake.notify_all();
        for (auto& thread : threads) thread.join();
    }

    Frontend& f;
    /// One per worker; worker 0 is the submitting thread.
    std::vector<std::unique_ptr<ReplayResources>> resources;
    std::vector<std::thread> threads;
    /// One backend list per list of the call, reused.
    std::vector<std::unique_ptr<::vitreo::graphics::BackendCommandList>> lists;

    std::mutex mutex;
    diagnostics::wait_trace::Condition<std::condition_variable> wake{
        diagnostics::wait_trace::Kind::D3d12Queue};
    diagnostics::wait_trace::Condition<std::condition_variable> finished{
        diagnostics::wait_trace::Kind::D3d12Queue};
    bool stopping{false};
    u64 job{0};
    // The current job.
    const std::vector<std::shared_ptr<const Recording>>* recordings{nullptr};
    u64 generation{0};
    std::atomic<usize> next{0};
    unsigned active{0};
    bool aborted{false};
    std::atomic<bool> failed{false};

    void replay_some(unsigned worker) {
        ReplayResources& rr = *resources[worker];
        // Scratch an earlier call left that the GPU has finished with.
        auto& backend = f.m_backend;
        std::erase_if(rr.scratch_textures, [&](const auto& s) {
            return s.generation != 0 && backend.generation_complete(s.generation);
        });
        std::erase_if(rr.scratch_heaps, [&](const auto& s) {
            return s.generation != 0 && backend.generation_complete(s.generation);
        });
        std::erase_if(rr.transient_heaps, [&](const auto& t) {
            return backend.generation_complete(t.generation);
        });
        bool abort = false;
        t_parallel_replay_abort = &abort;
        for (;;) {
            if (abort || failed.load(std::memory_order_relaxed)) break;
            const usize index = next.fetch_add(1, std::memory_order_relaxed);
            if (index >= recordings->size()) break;
            const Recording& recording = *(*recordings)[index];
            ::vitreo::graphics::BackendCommandListCapture capture(lists[index].get());
            if (!capture.active()) {
                abort = true;
                break;
            }
            f.replay_list_parallel(rr, generation, recording);
        }
        t_parallel_replay_abort = nullptr;
        if (abort) failed.store(true, std::memory_order_relaxed);
    }

    void worker_main(unsigned worker) {
        pthread_setname_np("d3d12 parallel replay");
        u64 seen = 0;
        for (;;) {
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return stopping || job != seen; });
                if (stopping) return;
                seen = job;
            }
            {
                const ::vitreo::graphics::AutoreleaseScope pool;
                replay_some(worker);
            }
            std::lock_guard lock(mutex);
            if (--active == 0) finished.notify_all();
        }
    }
};

bool Frontend::parallel_replay_eligible(const Recording& recording, usize* draws,
                                        usize* windowed_draws, const char** refusal) {
    // Why a list stays serial, in the profile's internal{} counts, or to
    // the caller that asked for it.
    const auto refuse = [refusal](const char* reason) {
        if (refusal != nullptr) {
            *refusal = reason;
        } else if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            ::vitreo::graphics::frame_profile::note_internal(reason);
        }
        return false;
    };
    // The pipeline's reason to stay serial, or null.
    const auto lowered_pso = [refusal](const PipelineState* pso) -> const char* {
        if (pso == nullptr) return nullptr;
        // Its passes share scratch, which a translation at Close has.
        if (pso->tessellation.active && refusal == nullptr) return "serial-list:tessellation";
        if (pso->mesh.active) return "serial-list:mesh";
        if (pso->raster.active) return "serial-list:raster";
        if (pso->stream_output.active) return "serial-list:stream-output";
        if (pso->view_instance_count > 1) return "serial-list:view-instancing";
        return nullptr;
    };
    if (recording.initial_pso != 0) {
        if (const char* why = lowered_pso(find_serial<PipelineState>(
                recording.initial_pso, recording.initial_pso_serial, Kind::PipelineState))) {
            return refuse(why);
        }
    }
    const PipelineState* current =
        recording.initial_pso != 0
            ? find_serial<PipelineState>(recording.initial_pso, recording.initial_pso_serial,
                                         Kind::PipelineState)
            : nullptr;
    const auto windowed = [](const PipelineState* pso) {
        return pso != nullptr && (pso->vs->heap_window.present || pso->ps->heap_window.present ||
                                  pso->cs->heap_window.present);
    };
    for (const Command& command : recording.commands) {
        const char* const why = std::visit(
            [&](const auto& c) -> const char* {
                using T = std::decay_t<decltype(c)>;
                if constexpr (std::is_same_v<T, cmd::SetPipelineState>) {
                    current = find_serial<PipelineState>(c.pso, c.serial,
                                                         Kind::PipelineState);
                    return lowered_pso(current);
                } else if constexpr (std::is_same_v<T, cmd::Draw> ||
                                     std::is_same_v<T, cmd::DrawIndexed> ||
                                     std::is_same_v<T, cmd::Dispatch>) {
                    if (draws != nullptr) ++*draws;
                    if (windowed_draws != nullptr && windowed(current)) ++*windowed_draws;
                    return nullptr;
                } else if constexpr (std::is_same_v<T, cmd::Query>) {
                    // Statistics queries build lowered variants. An occlusion
                    // counter's slots are free again only when a submitter
                    // says where its list ran: a translation at Close.
                    const bool occlusion = c.type == D3D12_QUERY_TYPE_OCCLUSION ||
                                           c.type == D3D12_QUERY_TYPE_BINARY_OCCLUSION;
                    return c.type == D3D12_QUERY_TYPE_TIMESTAMP ||
                                   (occlusion && refusal != nullptr)
                               ? nullptr
                               : "serial-list:query";
                } else if constexpr (std::is_same_v<T, cmd::SetStreamOutput>) {
                    return "serial-list:stream-output";
                } else if constexpr (std::is_same_v<T, cmd::ResolveQuery>) {
                    const Resource* dst =
                        refusal != nullptr
                            ? find_serial<Resource>(c.dst, c.dst_serial, Kind::Resource)
                            : nullptr;
                    return dst != nullptr && readback_host(*dst) != nullptr
                               ? nullptr
                               : "serial-list:resolve-query";
                } else if constexpr (std::is_same_v<T, cmd::SetPredication>) {
                    return "serial-list:predication";
                } else if constexpr (std::is_same_v<T, cmd::ExecuteIndirect>) {
                    // A bare draw or dispatch signature is the backend's
                    // indirect call, its count buffer applied on the GPU
                    // (Replayer::execute_indirect). Commands that also set
                    // root arguments or views are read back first.
                    const auto* signature = find_serial<CommandSignature>(
                        c.signature, c.signature_serial, Kind::CommandSignature);
                    if (signature != nullptr) {
                        const u32 type = signature->arguments.back().type;
                        if (signature->arguments.size() != 1 ||
                            (type != D3D12_INDIRECT_ARGUMENT_TYPE_DRAW &&
                             type != D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED &&
                             type != D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)) {
                            return "serial-list:execute-indirect";
                        }
                    }
                    if (draws != nullptr) ++*draws;
                    if (windowed_draws != nullptr && windowed(current)) ++*windowed_draws;
                    return nullptr;
                } else if constexpr (std::is_same_v<T, cmd::RenderPassSuspend> ||
                                     std::is_same_v<T, cmd::RenderPassResume>) {
                    return "serial-list:suspend-resume";
                } else if constexpr (
                    std::is_same_v<T, cmd::ClearState> ||
                    std::is_same_v<T, cmd::ExecuteBundle> ||
                    std::is_same_v<T, cmd::DispatchMesh> ||
                    std::is_same_v<T, cmd::WriteImmediate> ||
                    std::is_same_v<T, cmd::CopyTiles> ||
                    std::is_same_v<T, cmd::BuildAccelerationStructure> ||
                    std::is_same_v<T, cmd::CopyAccelerationStructure> ||
                    std::is_same_v<T, cmd::EmitAccelerationStructurePostbuild> ||
                    std::is_same_v<T, cmd::SetPipelineState1> ||
                    std::is_same_v<T, cmd::DispatchRays>) {
                    return "serial-list:other-command";
                } else {
                    return nullptr;
                }
            },
            command);
        if (why != nullptr) return refuse(why);
    }
    return true;
}

bool Frontend::execute_parallel(
    CommandQueue& queue, const std::vector<std::shared_ptr<const Recording>>& lists) {
    if (lists.size() < 2 || m_stage_capturing) {
        if (lists.size() < 2 && ::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            ::vitreo::graphics::frame_profile::note_internal("serial-run:one-list");
        }
        return false;
    }
    if (!m_backend.supports_command_lists()) return false;
    usize commands = 0;
    usize draws = 0;
    usize windowed_draws = 0;
    for (const auto& list : lists) {
        if (!parallel_replay_eligible(*list, &draws, &windowed_draws)) return false;
        commands += list->commands.size();
    }
    // Too little to share out.
    const auto refuse_call = [](const char* reason) {
        if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            ::vitreo::graphics::frame_profile::note_internal(reason);
        }
        return false;
    };
    if (commands < 256 && !m_parallel_replay_force) return refuse_call("serial-run:small");
    // A captured draw is recorded whole, as a draw that reads a heap window
    // always is (record_backend_draw); others record a few-hundred-byte
    // delta in order on one thread, which the capture would cost more than
    // the workers save (measured: frame bench, 4 lists of 1,500 draws).
    if (draws != 0 && windowed_draws * 2 < draws && !m_parallel_replay_force) {
        return refuse_call("serial-run:delta-recorded");
    }
    if (!m_parallel_replay) {
        const unsigned cores = std::max(2u, std::thread::hardware_concurrency());
        const unsigned workers = std::clamp(cores / 3u, 2u, 6u);
        m_parallel_replay = std::make_shared<ParallelReplay>(*this, workers);
    }
    ParallelReplay& pr = *m_parallel_replay;
    while (pr.lists.size() < lists.size()) {
        auto list = m_backend.create_command_list();
        if (!list) return false;
        pr.lists.push_back(std::move(list));
    }
    for (usize i = 0; i < lists.size(); ++i) {
        if (pr.lists[i]->operation_count() != 0 && !pr.lists[i]->reset()) return false;
    }
    // The generation the captured operations are submitted into: nothing
    // submits the stream before the lists below are.
    const u64 generation = m_backend.recording_generation();
    if (generation == 0) return false;
    pr.recordings = &lists;
    pr.generation = generation;
    pr.next.store(0, std::memory_order_relaxed);
    pr.failed.store(false, std::memory_order_relaxed);
    {
        std::lock_guard lock(pr.mutex);
        pr.active = static_cast<unsigned>(pr.threads.size());
        ++pr.job;
    }
    pr.wake.notify_all();
    pr.replay_some(0);
    {
        std::unique_lock lock(pr.mutex);
        pr.finished.wait(lock, [&] { return pr.active == 0; });
    }
    pr.recordings = nullptr;
    const bool failed = pr.failed.load(std::memory_order_relaxed);
    if (!failed) {
        for (usize i = 0; i < lists.size(); ++i) {
            if (!pr.lists[i]->close() || !m_backend.submit_command_list_once(pr.lists[i].get())) {
                // Lists before this one are submitted: the rest must be too,
                // in order, or the call loses work. Replay them serially.
                for (usize j = i; j < lists.size(); ++j) {
                    (void)pr.lists[j]->reset();
                }
                d3d12_dropped("parallel replay: a captured list could not be submitted");
                for (usize j = i; j < lists.size(); ++j) {
                    replay_list(queue, *lists[j]);
                }
                break;
            }
        }
    }
    for (usize i = 0; i < lists.size(); ++i) (void)pr.lists[i]->reset();
    if (failed) {
        ::vitreo::graphics::frame_profile::add(
            ::vitreo::graphics::frame_profile::Counter::ParallelReplayAborts);
        return false;
    }
    m_parallel_replay_lists.fetch_add(lists.size(), std::memory_order_relaxed);
    ::vitreo::graphics::frame_profile::add(
        ::vitreo::graphics::frame_profile::Counter::ParallelReplayLists, lists.size());
    return true;
}

}  // namespace vitreo::winapi::inline d3d12
