// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_submit_queue.mm
/// @brief Command-stream worker: encode recorded draws, then present.

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CoreFoundation/CoreFoundation.h>
#import <pthread.h>

#include <cstdlib>
#include <pthread.h>
#include <cmath>
#include "graphics/metal/graphics_metal_switches.hpp"
#include "core/base/profile_switches.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/common/frame_profile.hpp"
#include "graphics/contracts/present_pacing.hpp"
#include "graphics/metal/metal_submit_queue_internal.hpp"
#include "graphics/metal/metal_tiled.hpp"
#include "graphics/metal/metal_shared_resource.hpp"
#include "graphics/metal/metal_command.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_swapchain.hpp"
#include "graphics/metal/metal_texture.hpp"

#include <vitreo/present_cpu.hpp>
#include <vitreo/ab_cycle.hpp>
#include "graphics/contracts/delta_record.hpp"
#include "graphics/contracts/slim_record.hpp"

#include <algorithm>
#include <string>
#include <vector>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <utility>
#include "core/base/status_log.hpp"

namespace vitreo::graphics {

namespace trace = ::vitreo::diagnostics::wait_trace;

namespace {
// VITREO_LONG_WAITS (see winapi log_long_wait): host-side blocks over the
// threshold, to place a frame hitch.
inline void log_long_host_wait(const char* what,
                               std::chrono::steady_clock::time_point t0) {
    static const long long threshold_ns = [] {
        if (!switches::profile::long_waits.is_present()) return -1LL;
        const long ms = static_cast<long>(switches::profile::long_waits.value_i64());
        return static_cast<long long>(ms > 1 ? ms : 20) * 1000000LL;
    }();
    if (threshold_ns < 0) return;
    const long long ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - t0).count();
    if (ns < threshold_ns) return;
    unsigned long long tid = 0;
    pthread_threadid_np(nullptr, &tid);
    std::fprintf(stderr, "[long-wait] tid=%llu host:%s blocked=%.1fms\n", tid, what,
                 static_cast<double>(ns) / 1e6);
}
}  // namespace

thread_local std::vector<MetalSubmitQueue::Op>* MetalSubmitQueue::t_capture =
    nullptr;
thread_local MetalSubmitQueue::CommandListId MetalSubmitQueue::t_capture_id = 0;
thread_local std::vector<MetalSubmitQueue::CaptureReloc>*
    MetalSubmitQueue::t_capture_relocs = nullptr;
thread_local std::vector<MetalSubmitQueue::CaptureReloc>
    MetalSubmitQueue::t_pending_relocs;
thread_local MetalSubmitQueue::CaptureArena* MetalSubmitQueue::t_capture_arena =
    nullptr;
thread_local const char* MetalSubmitQueue::t_relocate_failure = nullptr;
thread_local u32 MetalSubmitQueue::t_relocated_draws = 0;
thread_local u64 MetalSubmitQueue::t_recorded_generation = 0;
thread_local MetalSubmitQueue* MetalSubmitQueue::t_immediate = nullptr;
thread_local MetalSubmitQueue::Work MetalSubmitQueue::t_work = MetalSubmitQueue::Work::None;
thread_local u32 MetalSubmitQueue::t_unordered = 0;

namespace {
/// MetalSubmitQueue::set_append_hook_for_test.
std::atomic<MetalSubmitQueue::AppendHook> g_append_hook{nullptr};
std::atomic<void*> g_append_hook_context{nullptr};
}  // namespace

void MetalSubmitQueue::append(Op&& op, bool pool_shared_access) {
    // Capture is per thread and needs no lock: begin_capture handed this thread a
    // stable vector address, and no other thread appends to it.
    if (t_capture != nullptr) {
        if (t_capture_relocs != nullptr) {
            // Relocated capture: a Draw takes the relocations its resolution
            // noted; only a render pass and its draws can be relocated.
            if (op.kind == OpKind::Draw) {
                const u32 index = static_cast<u32>(t_capture->size());
                for (CaptureReloc& reloc : t_pending_relocs) {
                    reloc.op = index;
                    t_capture_relocs->push_back(std::move(reloc));
                }
                ++t_relocated_draws;
            } else if (op.kind != OpKind::BeginPass &&
                       op.kind != OpKind::EndPass) {
                fail_relocated_capture(
                    "an operation other than a render pass and its draws");
            }
            t_pending_relocs.clear();
        }
        t_capture->push_back(std::move(op));
        t_recorded_generation = 0;  // runs when the list is executed
        return;
    }
    // Ordinary recording needs no Objective-C temporaries for a counter-only
    // dispatch. Shared-resource pulls can touch Metal state, so keep their
    // pool even when assembly skipped its own.
    const auto sync_shared = [&] {
        if (!pool_shared_access) {
            note_shared_access(op);
        } else if (!MetalSharedRegistry::instance().empty()) {
            @autoreleasepool {
                note_shared_access(op);
            }
        }
    };
    if (immediate_on_this_thread()) {
        sync_shared();
        encode_immediate(std::move(op));
        return;
    }
    sync_shared();
    const OpKind kind = op.kind;
    {
        std::unique_lock<std::mutex> lock(m_mu);
        join_work_locked(lock);
        // pass-fold: an op from outside the in-place path ends the candidate
        // (a reopened pass is split first, so the encoder sees the unfolded
        // stream). fold_settle_locked records an owed EndPass first
        // (pass-continue).
        fold_settle_locked();
        if (kind == OpKind::Present) m_recording_has_present = true;
        if (kind == OpKind::Draw) break_delta_chain_locked();
        m_recording.push_back(std::move(op));
        note_recorded_locked();
    }
    if (const auto hook = g_append_hook.load(std::memory_order_acquire))
        [[unlikely]] {
        const auto invoke_hook = [&] {
            hook(kind == OpKind::DownloadTexture ? TestAppendKind::DownloadTexture
                 : kind == OpKind::CopyBuffer    ? TestAppendKind::CopyBuffer
                                                 : TestAppendKind::Other,
                 g_append_hook_context.load(std::memory_order_acquire));
        };
        if (pool_shared_access) {
            @autoreleasepool { invoke_hook(); }
        } else {
            invoke_hook();
        }
    }
}

void MetalSubmitQueue::set_append_hook_for_test(AppendHook hook,
                                                void* context) noexcept {
    g_append_hook_context.store(context, std::memory_order_release);
    g_append_hook.store(hook, std::memory_order_release);
}

void MetalSubmitQueue::note_shared_access(const Op& op) {
    auto& shared = MetalSharedRegistry::instance();
    if (shared.empty()) return;
    // A Draw and its EndPass sit inside the pass their BeginPass opened; the
    // pull for them ran before that BeginPass. A debug marker touches no
    // resource.
    if (op.kind != OpKind::Draw && op.kind != OpKind::EndPass &&
        op.kind != OpKind::DebugMarker) {
        shared.acquire();
    }
    switch (op.kind) {
    case OpKind::BeginPass:
        if (!op.begin) break;
        for (u32 i = 0; i < op.begin->color_count && i < op.begin->colors.size();
             ++i) {
            shared.note_written_texture(op.begin->colors[i]);
        }
        shared.note_written_texture(op.begin->depth);
        shared.note_written_texture(op.begin->resolve);
        break;
    case OpKind::Draw:
        if (!op.draw) break;
        // Fragment UAVs: textures at uav_texture_base and up (below it are
        // read-only SRVs), buffers in ps_uav_buffer; the stream-output
        // capture buffer; and whatever a descriptor table reaches (resident
        // resources say nothing about access, so they count as written).
        for (u32 i = op.draw->uav_texture_base; i < op.draw->textures.size();
             ++i) {
            shared.note_written_texture(op.draw->textures[i]);
        }
        for (void* buffer : op.draw->ps_uav_buffer) {
            shared.note_written_buffer(buffer);
        }
        for (u32 i = 0; i < op.draw->vertex_stream_count &&
                        i < op.draw->vertex_slots.size();
             ++i) {
            if (op.draw->vertex_slots[i] == BACKEND_VERTEX_CAPTURE_BUFFER_INDEX) {
                shared.note_written_buffer(op.draw->vertex_buffers[i]);
            }
        }
        for (void* resource : op.draw->residency()) {
            shared.note_written_resource(resource);
        }
        break;
    case OpKind::Compute:
        if (!op.compute) break;
        for (u32 i = BACKEND_UAV_TEXTURE_BASE; i < op.compute->textures.size();
             ++i) {
            shared.note_written_texture(op.compute->textures[i]);
        }
        // Compute buffer slots do not say which are written (UAVs, stream
        // output targets, counters); a buffer's publication is only its
        // version, so marking a read one costs nothing but a version.
        for (void* buffer : op.compute->buffers) {
            shared.note_written_buffer(buffer);
        }
        for (void* resource : op.compute->resident) {
            shared.note_written_resource(resource);
        }
        break;
    case OpKind::Resolve:
    case OpKind::BlitRegion:
    case OpKind::UploadTexture:
        shared.note_written_texture(op.blit_dst);
        break;
    case OpKind::GenerateMips:
        shared.note_written_texture(op.blit_src);
        break;
    case OpKind::CopyBuffer:
    case OpKind::FillBuffer:
    case OpKind::DownloadTexture:
        shared.note_written_buffer(op.blit_dst);
        break;
    default:
        break;
    }
}

MetalSubmitQueue::MetalSubmitQueue() {
    m_thread = std::thread([this] { thread_main(); });
    VITREO_LOG("[metal] command stream started\n");
}

MetalSubmitQueue::~MetalSubmitQueue() {
    shutdown();
    clamp_arena_clear();
    // The process-wide queue is leaked (instance()), so this runs only for
    // a queue that is really destroyed; its push chunks go with it.
    std::lock_guard<std::mutex> lock(m_mu);
    recycle_push_arena_locked(m_recording_arena);
    for (u8* chunk : m_free_push_chunks) delete[] chunk;
    m_free_push_chunks.clear();
}

void MetalSubmitQueue::add_retired_locked(u64 gen) {
    if (gen <= m_gpu_gen) return;
    auto at = m_retired_ranges.end();
    while (at != m_retired_ranges.begin() && std::prev(at)->first > gen) --at;
    if (at != m_retired_ranges.begin() && std::prev(at)->last == gen - 1) {
        std::prev(at)->last = gen;
    } else {
        m_retired_ranges.insert(at, RetiredRange{gen, gen});
    }
}

bool MetalSubmitQueue::advance_gpu_gen_locked() {
    u64 gen = m_gpu_gen;
    for (;;) {
        u64 next = std::max(gen, m_stream_done);
        // The shared stream is done up to m_stream_done; the independent
        // lists among those generations may not be.
        if (!m_independent_open.empty()) {
            next = std::max(gen, std::min(next, m_independent_open.front() - 1));
        }
        while (!m_retired_ranges.empty() && m_retired_ranges.front().first - 1 <= next) {
            next = std::max(next, m_retired_ranges.front().last);
            m_retired_ranges.pop_front();
        }
        if (next == gen) break;
        gen = next;
    }
    if (gen == m_gpu_gen) return false;
    m_gpu_gen = gen;
    m_gpu_gen_published.store(gen, std::memory_order_release);
    while (!m_independent_gens.empty() && m_independent_gens.front() <= gen) {
        m_independent_gens.pop_front();
    }
    return true;
}

void MetalSubmitQueue::signal_gpu_gen(u64 gen) {
    std::lock_guard<std::mutex> lock(m_mu);
    m_stream_done = std::max(m_stream_done, gen);
    (void)advance_gpu_gen_locked();
    if (trace::on()) [[unlikely]] trace::signalled(&m_gpu_gen);
    m_cv.notify_all();
}

void MetalSubmitQueue::retire_host_only_list(u64 gen) {
    std::lock_guard<std::mutex> lock(m_mu);
    add_retired_locked(gen);
    if (advance_gpu_gen_locked()) m_cv.notify_all();
}

u64 MetalSubmitQueue::recording_generation() {
    if (immediate_on_this_thread()) return m_immediate_gen;
    // submit() pre-increments, so the list being recorded becomes gen+1.
    return m_submit_gen_published.load(std::memory_order_acquire) + 1;
}

u64 MetalSubmitQueue::completed_generation() {
    return m_gpu_gen_published.load(std::memory_order_acquire);
}

void MetalSubmitQueue::wait_until_idle_encode() {
    std::unique_lock<std::mutex> lock(m_mu);
    while (m_running.load(std::memory_order_acquire) &&
           (!encoders_idle_locked() || m_immediate_active || m_gpu_gen < m_submit_gen)) {
        if (pthread_main_np() != 0) {
            lock.unlock();
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true);
            lock.lock();
            if (encoders_idle_locked() && !m_immediate_active &&
                m_gpu_gen >= m_submit_gen) {
                break;
            }
        }
        m_cv.wait_for(lock, std::chrono::milliseconds(1));
    }
}

void MetalSubmitQueue::wait_until_present_idle() {
    std::unique_lock<std::mutex> lock(m_mu);
    while (m_running.load(std::memory_order_acquire) &&
           (!encoders_idle_locked() || m_immediate_active || m_presents_inflight != 0 ||
            m_gpu_gen < m_submit_gen)) {
        if (pthread_main_np() != 0) {
            lock.unlock();
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true);
            lock.lock();
            if (encoders_idle_locked() && !m_immediate_active &&
                m_presents_inflight == 0 && m_gpu_gen >= m_submit_gen) {
                break;
            }
        }
        m_cv.wait_for(lock, std::chrono::milliseconds(1));
    }
}

void MetalSubmitQueue::wait_encoded() {
    wait_until_idle_encode();
}

bool MetalSubmitQueue::submit_blocked_locked(bool present) const noexcept {
    const auto& pending = m_recording_independent ? m_independent_pending : m_pending;
    if (pending.size() >= kMaxPendingLists) return true;
    if (m_submit_gen - m_gpu_gen >= kMaxListsInFlight) return true;
    if (!present) return false;
    const u64 latency =
        graphics::g_present_frame_latency.load(std::memory_order_relaxed);
    if (m_present_count < latency) return false;
    const PresentGeneration& last = m_present_gens[(m_present_count - latency) % kMaxPresentLatency];
    return last.independent ? !independent_complete(last.gen) : last.gen > m_gpu_gen;
}

bool MetalSubmitQueue::submit_would_block() {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_running.load(std::memory_order_acquire) &&
           submit_blocked_locked(true);
}

u64 MetalSubmitQueue::submit() {
    if (immediate_on_this_thread()) {
        (void)flush_immediate();
        return m_submit_gen_published.load(std::memory_order_acquire);
    }
    std::unique_lock<std::mutex> lock(m_mu);
    if (m_running.load(std::memory_order_acquire) && m_recording.empty() &&
        m_prologue.empty()) {
        const bool empty_submit_fast = switches::graphics_metal::metal_empty_submit.enabled();
        if (empty_submit_fast && !diagnostics::ab_cycle_off("metal-empty-submit")) {
            // Folding can owe an EndPass even when no operation is apparent.
            // Settle it before deciding there is nothing to submit. No new
            // generation or retained work means no capacity is required.
            fold_settle_locked();
            if (m_recording.empty()) return m_submit_gen;
        }
    }
    // A plain flush (GetData, Flush, a readback's hand-off) used to wait until
    // fewer than two lists were GPU-incomplete. A D3D11 renderer polls queries
    // between draws, each poll a flush, so the render thread ran in lockstep
    // with a GPU that was idle ~60% of the time. The DISCARD and constant pools recycle
    // on GPU completion (completed_generation()), not on list counts, so
    // only the Present list needs to throttle -- by frames.
    bool present = m_recording_has_present;
    const auto throttle_t0 = std::chrono::steady_clock::now();
    const bool throttled = submit_blocked_locked(present);
    // Diagnostics distinguish encoder backlog, GPU-list capacity and frame
    // latency. These are backpressure waits, not submission acknowledgments.
    const unsigned initial_reason = m_pending.size() >= kMaxPendingLists ? 0u
        : m_submit_gen - m_gpu_gen >= kMaxListsInFlight ? 1u : 2u;
    // A frame-throttled Present gives up the frontend's API locks while it
    // waits (present_pacing.hpp). Taken back without m_mu held: the lock
    // order is API locks, then m_mu.
    const graphics::PresentWaitUnlock* unlocker =
        present ? graphics::t_present_wait_unlock : nullptr;
    bool released = false;
    while (m_running.load(std::memory_order_acquire) &&
           submit_blocked_locked(present)) {
        if (unlocker != nullptr && !released) {
            lock.unlock();
            unlocker->release(unlocker->context);
            released = true;
            lock.lock();
            continue;
        }
        if (pthread_main_np() != 0) {
            lock.unlock();
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true);
            lock.lock();
            if (!submit_blocked_locked(present)) break;
        }
        if (submit_blocked_locked(present)) {
            m_cv.wait_for(lock, std::chrono::milliseconds(1));
        }
    }
    if (released) {
        lock.unlock();
        unlocker->reacquire(unlocker->context);
        lock.lock();
        // Another thread may have submitted the Present meanwhile (a flush
        // takes the whole recording); what is recorded now is judged anew.
        present = m_recording_has_present;
        while (m_running.load(std::memory_order_acquire) &&
               submit_blocked_locked(present)) {
            m_cv.wait_for(lock, std::chrono::milliseconds(1));
        }
    }
    if (throttled) {
        log_long_host_wait(present ? "metal-present-throttle" : "metal-submit-throttle",
                           throttle_t0);
        if (present && frame_profile::enabled()) [[unlikely]] {
            frame_profile::add(frame_profile::Time::PresentWait,
                               static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - throttle_t0).count()));
        }
    }
    const bool profile_submits = switches::graphics_metal::metal_submit_profile.enabled();
    if (throttled && profile_submits) {
        struct Stats {
            std::chrono::steady_clock::time_point since{};
            u64 count[3]{};
            double ms[3]{};
        };
        static thread_local Stats stats;
        const auto now = std::chrono::steady_clock::now();
        if (stats.since == std::chrono::steady_clock::time_point{}) stats.since = throttle_t0;
        ++stats.count[initial_reason];
        stats.ms[initial_reason] += std::chrono::duration<double, std::milli>(now - throttle_t0).count();
        const double interval = std::chrono::duration<double>(now - stats.since).count();
        if (interval >= 1.0) {
            std::fprintf(stderr,
                "[metal-submit-profile] interval=%.3fs initial{pending=%llu/%.3fms gpu-lists=%llu/%.3fms present=%llu/%.3fms}\n",
                interval, static_cast<unsigned long long>(stats.count[0]), stats.ms[0],
                static_cast<unsigned long long>(stats.count[1]), stats.ms[1],
                static_cast<unsigned long long>(stats.count[2]), stats.ms[2]);
            stats = {};
            stats.since = now;
        }
    }
    // pass-fold: the list ends here, so does the candidate (split first when
    // it is a reopened pass still open, as the unfolded list would end).
    fold_settle_locked();
    if (!m_running.load(std::memory_order_acquire)) {
        for (Op& op : m_prologue) {
            release_op(op);
        }
        m_prologue.clear();
        for (Op& op : m_recording) {
            release_op(op);
        }
        m_recording.clear();
        recycle_push_arena_locked(m_recording_arena);
        m_recording_has_present = false;
        m_recording_unordered = false;
        return m_submit_gen;
    }
    if (!m_prologue.empty()) {
        // An insertion at the front of a deque leaves references to its
        // elements valid (the pass-fold state keeps one).
        m_recording.insert(m_recording.begin(),
                           std::make_move_iterator(m_prologue.begin()),
                           std::make_move_iterator(m_prologue.end()));
        m_prologue.clear();
    }
    if (m_recording.empty()) {
        return m_submit_gen;
    }
    if (m_independent != nullptr) [[unlikely]] order_recording_locked();
    ++m_submit_gen;
    m_submit_gen_published.store(m_submit_gen, std::memory_order_release);
    // delta-record: the next recording starts from a keyframe (its RED test
    // mutation drops this and the producer's generation check together).
    if (g_delta_mutation.load(std::memory_order_relaxed) !=
        static_cast<int>(DeltaMutation::NoRecordingKeyframe)) {
        break_delta_chain_locked();
    }
    // The push blocks go with the ops that point into them.
    PendingList list{std::move(m_recording), m_submit_gen, std::move(m_recording_arena)};
    m_recording.clear();  // moved from: valid, now explicitly empty
    m_recording_arena = PushArena{};
    if (present) {
        m_present_gens[m_present_count % kMaxPresentLatency] = {m_submit_gen, m_recording_independent};
        ++m_present_count;
        m_recording_has_present = false;
    }
    if (m_recording_independent) {
        m_independent_open.push_back(m_submit_gen);
        m_independent_gens.push_back(m_submit_gen);
        m_independent_submitted.store(m_submit_gen, std::memory_order_release);
        if (trace::on()) [[unlikely]] trace::signalled(&m_independent_pending);
        m_independent_pending.push_back(std::move(list));
        m_independent_cv.notify_one();
        return m_submit_gen;
    }
    if (trace::on()) [[unlikely]] trace::signalled(&m_pending);
    m_pending.push_back(std::move(list));
    m_cv.notify_all();
    return m_submit_gen;
}

bool MetalSubmitQueue::wait_for_generation(u64 generation) {
    if (immediate_on_this_thread()) {
        if (completed_generation() >= generation) return true;
        return wait_immediate(generation);
    }
    const trace::Reason why(trace::Kind::GpuDone, generation, reinterpret_cast<u64>(&m_gpu_gen));
    std::unique_lock<std::mutex> lock(m_mu);
    const auto done = [this, generation] {
        return m_gpu_gen >= generation ||
               !m_running.load(std::memory_order_acquire);
    };
    if (pthread_main_np() != 0) {
        // A preceding queued Present may need the main loop before the
        // encoder can reach this generation. Pump without either mutex.
        while (!done()) {
            lock.unlock();
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true);
            lock.lock();
            if (!done()) m_cv.wait_for(lock, std::chrono::milliseconds(1));
        }
    } else {
        m_cv.wait(lock, done);
    }
    return m_gpu_gen >= generation;
}

void MetalSubmitQueue::drain() {
    if (immediate_on_this_thread()) {
        (void)wait_immediate();
        return;
    }
    // Synchronous readers (blit_to_host, readback_w_slice, ...) drain and
    // then read a texture on a command buffer of their own: newer shared
    // contents another process published must be pulled in first.
    MetalSharedRegistry::instance().acquire();
    (void)submit();
    wait_until_present_idle();
}

void MetalSubmitQueue::drain_for_readback() {
    if (immediate_on_this_thread()) {
        (void)wait_immediate();
        return;
    }
    MetalSharedRegistry::instance().acquire();
    (void)submit();
    wait_until_idle_encode();
}

void MetalSubmitQueue::shutdown() {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_running.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        m_cv.notify_all();
        m_independent_cv.notify_all();
    }
    if (m_thread.joinable()) {
        m_thread.join();
    }
    if (m_independent_thread.joinable()) {
        m_independent_thread.join();
    }
}

void MetalSubmitQueue::thread_main() {
    // Scheduling only. The thread runs no guest code and idles more than
    // half of a frame, but the GPU and every fence a guest waits on sit
    // behind it, so it runs at USER_INTERACTIVE (P-cores first, ahead of
    // guest threads at USER_INITIATED). VITREO_METAL_ENCODE_QOS=0 restores
    // USER_INITIATED.
    pthread_set_qos_class_self_np(
        switches::graphics_metal::metal_encode_thread_qos.enabled()
            ? QOS_CLASS_USER_INTERACTIVE
            : QOS_CLASS_USER_INITIATED,
        0);
    for (;;) {
        std::unique_lock<std::mutex> native(m_native_mutex, std::defer_lock);
        OpList ops;
        u64 gpu_gen = 0;
        // push-intern: the list's push blocks, given back once it is encoded.
        PushArena arena;
        {
            const trace::Reason why(trace::Kind::MetalQueue, 1, reinterpret_cast<u64>(&m_pending));
            std::unique_lock<std::mutex> lock(m_mu);
            m_cv.wait(lock, [&] {
                return !m_pending.empty() ||
                       !m_running.load(std::memory_order_acquire);
            });
            // Wait above without native ownership, then take locks in their
            // single order. A direct lease may have consumed the stream while
            // we waited; check again after acquiring both locks.
            lock.unlock();
            native.lock();
            lock.lock();
            if (m_pending.empty() && m_running.load(std::memory_order_acquire))
                continue;
            if (m_pending.empty()) {
                for (Op& op : m_recording) {
                    release_op(op);
                }
                m_recording.clear();
                recycle_push_arena_locked(m_recording_arena);
                fold_reset_locked();
                return;
            }
            if (m_pending.front().is_block) {
                // A spliced command list goes to an encode lane: reserve its
                // place on the Metal queue here, in stream order, and go on
                // to the next list (metal_submit_queue_lanes.mm).
                std::vector<Op> block = std::move(m_pending.front().block);
                const u64 block_gen = m_pending.front().gen;
                std::shared_ptr<void> keep = std::move(m_pending.front().keep);
                std::shared_ptr<SpliceWork> work =
                    std::move(m_pending.front().work);
                m_pending.pop_front();
                m_cv.notify_all();  // a submit() waiting for queue room
                lock.unlock();
                dispatch_block(std::move(block), block_gen, std::move(keep),
                               std::move(work));
                continue;
            }
            ops = std::move(m_pending.front().ops);
            gpu_gen = m_pending.front().gen;
            arena = std::move(m_pending.front().arena);
            m_pending.pop_front();
            // Optional queue-depth evidence uses the lock already held for
            // this pop; unset adds no counters, atomics or extra locking.
            const bool depth_diag = switches::graphics_metal::compute_batch_diag.enabled();
            if (depth_diag) {
                struct Counts { u64 lists{0}, with_pending{0}; usize max_pending{0}; };
                static thread_local Counts counts;
                ++counts.lists;
                counts.with_pending += m_pending.empty() ? 0u : 1u;
                counts.max_pending = std::max(counts.max_pending, m_pending.size());
                if (counts.lists <= 32768 && (counts.lists & (counts.lists - 1)) == 0) {
                    std::fprintf(stderr, "[compute-queue] lists=%llu lists_with_pending=%llu max_pending_others=%zu\n",
                                 static_cast<unsigned long long>(counts.lists),
                                 static_cast<unsigned long long>(counts.with_pending),
                                 counts.max_pending);
                }
            }
            m_encode_busy = true;
            m_cv.notify_all();   // a submit() waiting for queue room
        }

        encode_list(*this, ops, arena, gpu_gen, m_encode_busy);
    }
}

void MetalSubmitQueue::encode_list(MetalSubmitQueue& encoder, OpList& ops, PushArena& arena,
                                   u64 gpu_gen, bool& busy) {
    encoder.encode_draws(ops, gpu_gen);
    // delta-record: the references the list's DeltaDraws carry, released
    // with the ops below, outside the lock.
    std::vector<void*> releases = std::move(arena.releases);
    arena.releases.clear();
    // The same for the arenas of the command lists in it: the last one to
    // let go of an arena releases every handle the list's draws used.
    std::vector<std::shared_ptr<void>> kept = std::move(arena.keep);
    arena.keep.clear();

    const Op* const present = present_of(ops);
    {
        std::lock_guard<std::mutex> lock(m_mu);
        // The encoder copied every block where it bound it.
        recycle_push_arena_locked(arena);
        busy = false;
        if (present != nullptr) ++m_presents_inflight;
        m_cv.notify_all();
    }

    if (present != nullptr) {
        encoder.show_present(present);
        std::lock_guard<std::mutex> lock(m_mu);
        --m_presents_inflight;
        m_cv.notify_all();
    }

    {
        // The list's own blocks too go back to the threads that record.
        const BlockRecycler::GiveBatch batch;
        OpList encoded = std::move(ops);
        for (Op& op : encoded) {
            release_op(op);
        }
        encoded.clear();
        kept.clear();
    }
    for (void* handle : releases) release_draw_handle(handle);
}

} // namespace vitreo::graphics
