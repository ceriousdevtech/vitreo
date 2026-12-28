// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_submit_queue_lanes.mm
/// @brief Encode lanes: spliced command lists folded and encoded off the
///        encode thread, each in a command buffer enqueued in stream order.
///
/// A D3D11 command list a deferred context translated at record time
/// (splice_captured) reaches the stream as a list of its own, one
/// generation, with nothing else in it. The encode thread does not encode
/// it: it takes a command buffer from the device queue, enqueues it -- which
/// fixes its place among the stream's command buffers, Apple: "enqueue ...
/// reserves a place for the command buffer on the command queue" -- and
/// hands it to a lane. The lane folds the list's passes (the pass-fold the
/// stream applies at record time, on a queue of its own), encodes, and
/// commits. A command buffer enqueued earlier runs earlier however late it
/// is committed, so the GPU sees the stream's order; the encode thread is
/// free for the next list meanwhile.
///
/// Generations: the block is gen G, and everything it binds was stamped G
/// at splice (splice_captured submits the recording first), so nothing it
/// reads is reclaimed before G completes. Its completion handler reports G
/// to the process queue like any list's.

#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#import <pthread.h>

#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_submit_queue_internal.hpp"
#include "graphics/metal/metal_command.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_texture.hpp"
#include "graphics/metal/metal_swapchain.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace vitreo::graphics {

struct MetalSubmitQueue::LanePool {
    std::mutex mu;
    diagnostics::wait_trace::Condition<std::condition_variable> cv{
        diagnostics::wait_trace::Kind::MetalQueue};
    std::deque<LaneJob> jobs;
};

MetalSubmitQueue::MetalSubmitQueue(LaneTag) noexcept {
    m_lane = true;
}

bool MetalSubmitQueue::encode_lanes_enabled() noexcept {
    const bool enabled = switches::graphics_metal::metal_encode_lanes.enabled();
    return enabled;
}

namespace {

unsigned lane_count() {
    // Half the host's cores, 2..6: the guest's own threads record these
    // lists, and the stream keeps its encode thread.
    const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
    return std::clamp(cores / 2u, 2u, 6u);
}

}  // namespace

void MetalSubmitQueue::dispatch_block(std::vector<Op>&& ops, u64 gen,
                                      std::shared_ptr<void> keep,
                                      std::shared_ptr<SpliceWork> work) {
    // Encode thread, between lists: the stream's previous list is committed
    // (encode_draws commits each list), so this command buffer follows it.
    void* reserved = nullptr;
    @autoreleasepool {
        id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)
            MetalDevice::instance().command_queue_ptr();
        id<MTLCommandBuffer> buffer = [queue commandBuffer];
        gpu_watch::enqueue((__bridge void*)buffer);
        reserved = (__bridge_retained void*)buffer;
    }
    if (m_lane_pool == nullptr) {
        // Leaked with the process queue, as the queue itself is.
        m_lane_pool = new LanePool();
        const unsigned count = lane_count();
        for (unsigned i = 0; i < count; ++i) {
            auto* lane = new MetalSubmitQueue(LaneTag{});
            std::thread(&MetalSubmitQueue::lane_main, m_lane_pool, lane).detach();
        }
        std::fprintf(stderr, "[metal] %u encode lanes started\n", count);
    }
    {
        std::lock_guard<std::mutex> lock(m_lane_pool->mu);
        m_lane_pool->jobs.push_back(
            LaneJob{std::move(ops), gen, reserved, std::move(keep),
                    std::move(work)});
    }
    m_lane_pool->cv.notify_one();
}

void MetalSubmitQueue::lane_main(LanePool* pool, MetalSubmitQueue* lane) {
    pthread_setname_np("vitreo-metal-lane");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    for (;;) {
        LaneJob job;
        {
            std::unique_lock<std::mutex> lock(pool->mu);
            pool->cv.wait(lock, [&] { return !pool->jobs.empty(); });
            job = std::move(pool->jobs.front());
            pool->jobs.pop_front();
        }
        lane->encode_block(job);
    }
}

void MetalSubmitQueue::encode_block(LaneJob& job) {
    OpList ops;
    PushArena arena;
    if (job.work) {
        // The splice snapshotted its sources' storage in stream order; the
        // per-draw relocation work runs here, in parallel with the stream
        // and with other lists. The block is generation job.gen exactly, so
        // its tables' slices are tagged with it.
        splice_apply(job.ops, *job.work, job.gen);
        job.work.reset();
    }
    {
        // The stream's pass rules (pass-fold, pass-continue, trailing
        // clears) on this lane's own recording: each captured draw began a
        // pass of its own, and encoded as captured, each became an encoder
        // that loads and stores every attachment. The ops already hold their
        // references (a captured BeginPass retained its attachments) and own
        // their push bytes.
        std::lock_guard<std::mutex> lock(m_mu);
        const u64 folded = m_passes_folded;
        std::vector<std::pair<u64, u64>> ids;  // captured pass id -> lane id
        const auto lane_id = [&](u64 captured) {
            for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
                if (it->first == captured) return it->second;
            }
            return captured;
        };
        for (Op& op : job.ops) {
            switch (op.kind) {
            case OpKind::BeginPass:
                if (op.begin) {
                    const u64 captured = op.pass_id;
                    const u64 id = begin_pass_locked(std::move(*op.begin),
                                                     /*retained=*/true);
                    ids.emplace_back(captured, id);
                    break;
                }
                [[fallthrough]];
            default:
                fold_settle_locked();
                if (op.pass_id != 0) op.pass_id = lane_id(op.pass_id);
                m_recording.push_back(std::move(op));
                break;
            case OpKind::Draw:
                if (op.draw) {
                    materialize_end_locked();
                    const u64 id = lane_id(op.pass_id);
                    if (op.resumed) resume_pass_locked(id);
                    draw_locked(std::move(op.draw), id);
                    break;
                }
                fold_settle_locked();
                m_recording.push_back(std::move(op));
                break;
            case OpKind::EndPass:
                (void)end_pass_locked(lane_id(op.pass_id));
                break;
            }
        }
        fold_settle_locked();
        instance().m_lane_passes_folded.fetch_add(m_passes_folded - folded, std::memory_order_relaxed);
        ops = std::move(m_recording);
        m_recording.clear();
        arena = std::move(m_recording_arena);
        m_recording_arena = PushArena{};
    }
    job.ops.clear();  // moved-from husks: they name nothing
    if (!m_recorder) {
        m_recorder = std::make_unique<MetalCommandRecorder>(
            MetalDevice::instance().command_queue_ptr());
    }
    // encode_draws commits it with the generation's completion handler; an
    // empty block still commits, so the reserved place never stalls the queue.
    m_recorder->adopt_command_buffer(job.command_buffer);
    job.command_buffer = nullptr;
    encode_draws(ops, job.gen);
    std::vector<void*> releases = std::move(arena.releases);
    arena.releases.clear();
    {
        std::lock_guard<std::mutex> lock(m_mu);
        recycle_push_arena_locked(arena);
    }
    for (Op& op : ops) release_op(op);
    ops.clear();
    for (void* handle : releases) release_draw_handle(handle);
    job.keep.reset();  // encoded: the push blocks are no longer read
}

}  // namespace vitreo::graphics
