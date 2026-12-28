// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_cs.cpp
/// @brief Serial D3D9 draw/clear worker. Does not touch the Metal CS wait
///        path: T1 opens the pass; the worker records CsDraw / EndPass /
///        GPU clear only.

#include <cstdlib>
#include "winapi/graphics/d3d9/d3d9_cs.hpp"
#include "core/base/profile_switches.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>

#include <chrono>
#include <cstdio>
#include <set>
#include <string_view>
#include <utility>
#include "core/base/status_log.hpp"

namespace vitreo::winapi::inline d3d9 {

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

/// A draw nothing was recorded for is missing from the picture: say so, each
/// reason once.
void report_draw_outcome(const D3d9DrawSnapshot& draw, const char* dropped) {
    if (draw.capture_draw != 0) D3D9Manager::draw_capture_outcome(draw.capture_draw, dropped);
    if (dropped == nullptr) return;
    static std::set<std::string_view> reported;  // the worker's
    if (reported.insert(dropped).second) {
        std::fprintf(stderr,
                     "[vitreo] UNIMPLEMENTED d3d9!Draw: %s (vs=0x%08x ps=0x%08x fvf=0x%08x "
                     "elements=%u); the draw is left out\n",
                     dropped, draw.vertex_shader, draw.pixel_shader, draw.fvf, draw.element_count);
    }
}
}  // namespace

D3d9SubmitQueue& D3d9SubmitQueue::instance() {
    // Leaked: same lifetime as MetalSubmitQueue. A worker or T1 flush
    // during process teardown must not lock a destroyed mutex.
    static D3d9SubmitQueue* queue = new D3d9SubmitQueue();
    return *queue;
}

D3d9SubmitQueue::D3d9SubmitQueue() {
    m_thread = std::thread([this] { thread_main(); });
    VITREO_LOG("[d3d9] command stream started\n");
}

D3d9SubmitQueue::~D3d9SubmitQueue() {
    shutdown();
}

void D3d9SubmitQueue::enqueue_op(D3d9CsOp&& op) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (!m_running.load(std::memory_order_acquire)) {
        return;
    }
    m_queue.push_back(std::move(op));
    ++m_submit_gen;
    // Waking the worker is a kernel round trip, and it drains a draw far
    // faster than the guest records one, so waking it per op paid that
    // syscall on nearly every draw. Wake it once a batch is queued;
    // wait_until_idle wakes it for whatever is left.
    if (m_worker_sleeping && m_queue.size() >= kWakeBatch) {
        m_cv.notify_one();
    }
}

void D3d9SubmitQueue::enqueue_draw(D3d9DrawSnapshot&& snap) {
    enqueue_op(D3d9CsOp{std::move(snap)});
}

void D3d9SubmitQueue::enqueue_clear(D3d9ClearSnapshot&& snap) {
    enqueue_op(D3d9CsOp{std::move(snap)});
}

void D3d9SubmitQueue::enqueue_color_fill(D3d9ColorFillSnapshot&& snap) {
    enqueue_op(D3d9CsOp{std::move(snap)});
}

void D3d9SubmitQueue::wait_until_idle() {
    const auto wait_t0 = std::chrono::steady_clock::now();
    struct LogOnExit {
        std::chrono::steady_clock::time_point t0;
        ~LogOnExit() { log_long_host_wait("d3d9-cs-wait", t0); }
    } log_on_exit{wait_t0};
    std::unique_lock<std::mutex> lock(m_mu);
    while (m_running.load(std::memory_order_acquire) &&
           (m_busy || !m_queue.empty() || m_done_gen < m_submit_gen)) {
        // Another thread may have queued a partial batch meanwhile.
        if (m_worker_sleeping && !m_queue.empty()) {
            m_cv.notify_all();
        }
        if (pthread_main_np() != 0) {
            lock.unlock();
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true);
            lock.lock();
            if (!m_busy && m_queue.empty() && m_done_gen >= m_submit_gen) {
                break;
            }
        }
        m_cv.wait_for(lock, std::chrono::milliseconds(1));
    }
}

void D3d9SubmitQueue::flush() {
    wait_until_idle();
}

u64 D3d9SubmitQueue::position() {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_submit_gen;
}

bool D3d9SubmitQueue::executed(u64 position) {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_done_gen >= position;
}

void D3d9SubmitQueue::drain() {
    wait_until_idle();
}

void D3d9SubmitQueue::shutdown() {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_running.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        m_cv.notify_one();
    }
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

void D3d9SubmitQueue::clear_pipeline_cache() {
    std::lock_guard<std::mutex> lock(m_mu);
    m_pipelines.clear();
}

::vitreo::graphics::BackendPipeline* D3d9SubmitQueue::cached_pipeline(u64 key) {
    std::lock_guard<std::mutex> lock(m_mu);
    const auto found = m_pipelines.find(key);
    if (found == m_pipelines.end()) {
        return nullptr;
    }
    return found->second.get();
}

void D3d9SubmitQueue::store_pipeline(
    u64 key, std::unique_ptr<::vitreo::graphics::BackendPipeline> pipeline) {
    std::lock_guard<std::mutex> lock(m_mu);
    m_pipelines[key] = std::move(pipeline);
}

std::vector<u32> D3d9SubmitQueue::take_completed_retains() {
    std::lock_guard<std::mutex> lock(m_mu);
    std::vector<u32> out;
    out.swap(m_completed_retains);
    return out;
}

void D3d9SubmitQueue::thread_main() {
    std::vector<D3d9CsOp> batch;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(m_mu);
            while (m_queue.empty() && m_running.load(std::memory_order_acquire)) {
                m_worker_sleeping = true;
                m_cv.wait(lock);
                m_worker_sleeping = false;
            }
            if (m_queue.empty()) {
                return;
            }
            // Take everything queued at once: popping the front of the
            // vector one op at a time would move every later snapshot.
            batch.clear();
            batch.swap(m_queue);
            m_busy = true;
        }

        for (usize i = 0; i < batch.size(); ++i) {
            D3d9CsOp& op = batch[i];
            std::vector<u32> retained;
            if (auto* draw = std::get_if<D3d9DrawSnapshot>(&op)) {
                if (draw->manager != nullptr && draw->render_pass != nullptr) {
                    report_draw_outcome(*draw, draw->manager->execute_recorded_draw(*draw));
                }
                retained = std::move(draw->retained);
            } else if (auto* clear = std::get_if<D3d9ClearSnapshot>(&op)) {
                if (clear->manager != nullptr) {
                    clear->manager->execute_recorded_clear(*clear);
                }
                retained = std::move(clear->retained);
            } else if (auto* fill = std::get_if<D3d9ColorFillSnapshot>(&op)) {
                if (fill->manager != nullptr) {
                    fill->manager->execute_recorded_color_fill(*fill);
                }
                retained = std::move(fill->retained);
            }
            // Release the snapshot's references (frozen tables, buffers)
            // before the op counts as done.
            op = D3d9CsOp{};

            std::lock_guard<std::mutex> lock(m_mu);
            m_completed_retains.insert(m_completed_retains.end(),
                                       retained.begin(), retained.end());
            ++m_done_gen;
            if (i + 1 == batch.size()) {
                m_busy = false;
                m_cv.notify_all();
            }
        }
    }
}

void D3D9Manager::execute_recorded_clear(D3d9ClearSnapshot& snap) {
    if (snap.pass_to_end) {
        (void)snap.pass_to_end->end();
        snap.pass_to_end.reset();
    }
    if (snap.partial) {
        // Only the clear rectangles, each a fill recorded in order with the
        // draws around it.
        for (const auto& r : snap.rects) {
            if ((snap.flags & D3DCLEAR_TARGET) != 0) {
                for (size_t slot = 0; slot < snap.rt_colors.size(); ++slot) {
                    ::vitreo::graphics::BackendTexture2D* target = snap.rt_colors[slot];
                    if (target == nullptr || snap.color_texel_bytes[slot] == 0) continue;
                    (void)target->fill_texels(snap.color_texels[slot].data(),
                                              snap.color_texel_bytes[slot],
                                              snap.rt_color_levels[slot],
                                              snap.rt_color_slices[slot], 1, r[0], r[1],
                                              r[2], r[3]);
                }
            }
        }
    } else if ((snap.flags & D3DCLEAR_TARGET) != 0) {
        if (snap.to_back_buffer) {
            if (snap.swap_chain != nullptr) {
                (void)snap.swap_chain->clear_back_buffer(snap.color);
            }
        }
        for (size_t slot = 0; slot < snap.rt_colors.size(); ++slot) {
            ::vitreo::graphics::BackendTexture2D* target = snap.rt_colors[slot];
            if (target == nullptr) continue;
            const unsigned slice = snap.rt_color_slices[slot];
            if (target->desc().cube || target->desc().array_size > 1) {
                (void)target->clear_render_target_level(snap.color, 0, slice,
                                                        1);
            } else {
                (void)target->clear_render_target(snap.color);
            }
        }
    }
    if (snap.depth_target == nullptr) return;
    const auto stencil = static_cast<u8>(snap.stencil);
    if (snap.depth_rects.empty()) {
        // Recorded as a pass that only clears; the next pass that attaches
        // this texture takes the clear over as its load action.
        (void)snap.depth_target->clear_depth_stencil_aspects(
            snap.depth, stencil, snap.clear_depth, snap.clear_stencil,
            snap.depth_level, snap.depth_slice, 1);
        return;
    }
    for (const auto& r : snap.depth_rects) {
        if (snap.clear_depth) {
            (void)snap.depth_target->fill_depth_stencil(
                false, snap.depth, 0, snap.depth_level, snap.depth_slice, 1,
                r[0], r[1], r[2], r[3]);
        }
        if (snap.clear_stencil) {
            (void)snap.depth_target->fill_depth_stencil(
                true, 0.0f, stencil, snap.depth_level, snap.depth_slice, 1,
                r[0], r[1], r[2], r[3]);
        }
    }
}

void D3D9Manager::execute_recorded_color_fill(D3d9ColorFillSnapshot& snap) {
    if (snap.pass_to_end) {
        (void)snap.pass_to_end->end();
        snap.pass_to_end.reset();
    }
    if (snap.backend != nullptr) {
        if (snap.backend->desc().cube || snap.backend->desc().array_size > 1) {
            (void)snap.backend->clear_render_target_level(
                snap.color, snap.mip_level, snap.slice, 1);
        } else {
            (void)snap.backend->clear_render_target(snap.color);
        }
    }
}

} // namespace vitreo::winapi::d3d9
