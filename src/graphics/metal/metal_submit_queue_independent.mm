// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_submit_queue_independent.mm
/// @brief The independent stream: lists that run beside the shared stream,
///        in a Metal command queue of their own.
///
/// Every guest queue records into one stream, which the GPU runs in the order
/// it was submitted. That order is more than D3D12 promises (Learn, "User mode
/// heap synchronization": queues run independently, only fences order them),
/// and for a D3D12_COMMAND_QUEUE_PRIORITY_HIGH queue it is wrong in practice: a
/// program puts short work with a deadline there, such as the composition of a
/// frame it is about to present, and waits for it on the CPU. Behind a whole
/// frame of another queue that wait is as long as the frame.
///
/// Such a queue's operations go through the same recording, one stream's at a
/// time (select_recording), and its lists take their generation from the same
/// count. A thread of its own encodes them into a second MTLCommandQueue, which
/// the GPU schedules beside the first. Fences are MTLSharedEvents, so the
/// guest's order the two streams as they are.
///
/// Generations then complete out of order. completed_generation() stays what
/// its callers take it for, the newest one with every earlier one done; whoever
/// waits for independent work alone uses independent_complete().
///
/// What no fence of the guest orders is ordered here: a new resource's initial
/// contents are written in the shared stream or in a command buffer of their
/// own, and the guest may use the resource on any queue at once. The source of
/// such work signals an event behind it, and a list of the other stream
/// submitted after it waits for that value (order_recording_locked). A list
/// only ever waits for what was submitted before it, so the streams cannot
/// wait for each other in a circle.

#import <Metal/Metal.h>
#import <CoreFoundation/CoreFoundation.h>
#import <pthread.h>

#include "graphics/common/frame_profile.hpp"
#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_command.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_residency.hpp"
#include "graphics/metal/metal_shared_resource.hpp"
#include "graphics/metal/metal_texture.hpp"
#include "graphics/metal/metal_tiled.hpp"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <thread>
#include <utility>

namespace vitreo::graphics {

namespace trace = ::vitreo::diagnostics::wait_trace;

MetalSubmitQueue::MetalSubmitQueue(IndependentTag, void* native_queue) noexcept
    : m_native_queue(native_queue) {}

void* MetalSubmitQueue::native_queue() const {
    return m_native_queue != nullptr ? m_native_queue : MetalDevice::instance().command_queue_ptr();
}

bool MetalSubmitQueue::start_independent() {
    if (independent_queue() != nullptr) return true;
    static std::mutex starting;
    std::lock_guard<std::mutex> once(starting);
    if (independent_queue() != nullptr) return true;
    if (m_independent_failed || !m_running.load(std::memory_order_acquire)) return false;
    @autoreleasepool {
        id<MTLDevice> device = (__bridge id<MTLDevice>)MetalDevice::instance().device_ptr();
        // As many command buffers as the first queue holds (metal_device.mm).
        id<MTLCommandQueue> queue = [device newCommandQueueWithMaxCommandBufferCount:1024];
        id<MTLSharedEvent> stream = [device newSharedEvent];
        id<MTLSharedEvent> independent = [device newSharedEvent];
        id<MTLSharedEvent> apart = [device newSharedEvent];
        id<MTLSharedEvent> barrier = [device newSharedEvent];
        if (queue == nil || stream == nil || independent == nil || apart == nil || barrier == nil) {
            m_independent_failed = true;
            return false;
        }
        queue.label = @"vitreo independent";
        MetalResidency::instance().add_queue((__bridge void*)queue);
        MetalTiled::instance().add_queue((__bridge void*)queue);
        // All leaked with this queue.
        void* const native = (__bridge_retained void*)queue;
        auto* const encoder = new MetalSubmitQueue(IndependentTag{}, native);
        encoder->m_barrier.event = (__bridge_retained void*)barrier;
        {
            std::lock_guard<std::mutex> lock(m_apart_mu);
            m_apart_order.event = (__bridge_retained void*)apart;
        }
        {
            std::lock_guard<std::mutex> lock(m_mu);
            m_stream_order.event = (__bridge_retained void*)stream;
            m_independent_order.event = (__bridge_retained void*)independent;
            m_independent = encoder;
            // Resources made so far may still be waiting for their contents.
            fold_settle_locked();
            ++m_stream_order.value;
            push_order_op_locked(false, m_stream_order);
        }
        (void)submit();
        commit_unordered((__bridge void*)[(__bridge id<MTLCommandQueue>)
                                              MetalDevice::instance().command_queue_ptr() commandBuffer]);
        m_independent_thread = std::thread([this] { independent_main(); });
        m_independent_queue.store(native, std::memory_order_release);
    }
    return true;
}

MetalSubmitQueue::Work MetalSubmitQueue::set_work(Work work) {
    const Work previous = t_work;
    // A capture and a direct lease record nothing here; the list or the
    // lease's work belongs to whoever submits it.
    const bool records = t_capture == nullptr && !immediate_on_this_thread();
    if (work == Work::Independent) {
        if (!MetalSharedRegistry::instance().empty() && !m_independent_ended.exchange(true)) {
            // From here on such a queue's work runs in the shared stream,
            // behind what the other one still holds.
            join_independent();
        }
        if (!records || m_independent_ended.load(std::memory_order_acquire) || !start_independent()) {
            work = Work::Queue;
        }
    }
    t_work = work;
    if (!records || independent_queue() == nullptr) return previous;
    std::unique_lock<std::mutex> lock(m_mu);
    // What is left at the end of a queue's operation (a wait on a fence, which
    // submits nothing) goes with its next one, or ahead of the next work of
    // the other stream.
    if (work != Work::None) select_recording(lock, work == Work::Independent);
    return previous;
}

void MetalSubmitQueue::select_recording(std::unique_lock<std::mutex>& lock, bool independent) {
    while (m_recording_independent != independent) {
        // An owed EndPass is an operation too.
        fold_settle_locked();
        if (m_recording.empty() && m_prologue.empty()) {
            m_recording_independent = independent;
            return;
        }
        lock.unlock();
        (void)submit();
        lock.lock();
    }
}

void MetalSubmitQueue::join_work(std::unique_lock<std::mutex>& lock) {
    select_recording(lock, t_work == Work::Independent);
    if (t_work == Work::None || t_unordered != 0) m_recording_unordered = true;
}

void MetalSubmitQueue::join_independent() {
    if (independent_queue() == nullptr) return;
    std::unique_lock<std::mutex> lock(m_mu);
    select_recording(lock, true);
    fold_settle_locked();
    ++m_independent_order.value;
    push_order_op_locked(false, m_independent_order);
    select_recording(lock, false);
}

bool MetalSubmitQueue::order_pending(OrderEvent& order) {
    if (order.passed == order.value) return false;
    @autoreleasepool {
        order.passed = std::min(order.value,
                                static_cast<u64>(((__bridge id<MTLSharedEvent>)order.event).signaledValue));
    }
    return order.passed != order.value;
}

void MetalSubmitQueue::push_order_op_locked(bool wait, const OrderEvent& order) {
    Op op{};
    op.kind = wait ? OpKind::WaitFence : OpKind::SignalFence;
    op.fence_event = order.event;
    op.fence_value = order.value;
    retain(op.fence_event);
    if (wait) m_recording.push_front(std::move(op));
    else m_recording.push_back(std::move(op));
}

void MetalSubmitQueue::order_recording_locked() {
    OrderEvent& own = m_recording_independent ? m_independent_order : m_stream_order;
    OrderEvent& other = m_recording_independent ? m_stream_order : m_independent_order;
    const auto wait_for = [&](const OrderEvent& order, const char* counter) {
        push_order_op_locked(true, order);
        if (frame_profile::enabled()) [[unlikely]] frame_profile::note_internal(counter);
    };
    if (order_pending(other)) {
        wait_for(other, m_recording_independent ? "independent-waits-stream" : "stream-waits-independent");
    }
    if (m_recording_independent) {
        // The shared stream needs no wait: those buffers are committed to its
        // own command queue.
        OrderEvent apart{m_apart_order.event, m_apart_value.load(std::memory_order_acquire), m_apart_passed};
        if (order_pending(apart)) wait_for(apart, "independent-waits-contents");
        m_apart_passed = apart.passed;
    }
    if (m_recording_unordered) {
        ++own.value;
        push_order_op_locked(false, own);
        m_recording_unordered = false;
    }
}

void MetalSubmitQueue::commit_unordered(void* command_buffer) {
    id<MTLCommandBuffer> buffer = (__bridge id<MTLCommandBuffer>)command_buffer;
    std::lock_guard<std::mutex> lock(m_apart_mu);
    if (m_apart_order.event == nullptr) {
        [buffer commit];
        return;
    }
    const u64 value = ++m_apart_order.value;
    [buffer encodeSignalEvent:(__bridge id<MTLSharedEvent>)m_apart_order.event value:value];
    [buffer commit];
    m_apart_value.store(value, std::memory_order_release);
}

u64 MetalSubmitQueue::submit_independent() {
    (void)submit();
    return independent_generation();
}

bool MetalSubmitQueue::wait_for_independent(u64 generation) {
    if (independent_complete(generation)) return true;
    const trace::Reason why(trace::Kind::GpuDone, generation, reinterpret_cast<u64>(&m_independent_done));
    std::unique_lock<std::mutex> lock(m_mu);
    const auto done = [&] {
        return independent_complete(generation) || !m_running.load(std::memory_order_acquire);
    };
    if (pthread_main_np() != 0) {
        // As wait_for_generation: a present may need the main loop.
        while (!done()) {
            lock.unlock();
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true);
            lock.lock();
            if (!done()) m_cv.wait_for(lock, std::chrono::milliseconds(1));
        }
    } else {
        m_cv.wait(lock, done);
    }
    return independent_complete(generation);
}

u64 MetalSubmitQueue::stream_lists_in_flight() {
    std::lock_guard<std::mutex> lock(m_mu);
    const u64 done = std::max(m_gpu_gen, m_stream_done);
    u64 lists = m_submit_gen - done;
    for (auto gen = m_independent_gens.rbegin(); gen != m_independent_gens.rend() && *gen > done; ++gen) {
        --lists;
    }
    return lists;
}

void MetalSubmitQueue::independent_completed(u64 gen) {
    m_independent->finish_visibility_carries(gen);
    {
        std::lock_guard<std::mutex> lock(m_mu);
        std::erase(m_independent_open, gen);
        add_retired_locked(gen);
        (void)advance_gpu_gen_locked();
        if (gen > m_independent_done.load(std::memory_order_relaxed)) {
            m_independent_done.store(gen, std::memory_order_release);
        }
        if (trace::on()) [[unlikely]] trace::signalled(&m_independent_done);
        m_cv.notify_all();
    }
    MetalResidency::instance().independent_completed(gen);
}

void MetalSubmitQueue::independent_main() {
    pthread_setname_np("vitreo-metal-independent");
    // As thread_main, and more so: what is encoded here has a deadline.
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;) {
        OpList ops;
        PushArena arena;
        u64 gen = 0;
        {
            const trace::Reason why(trace::Kind::MetalQueue, 2,
                                    reinterpret_cast<u64>(&m_independent_pending));
            std::unique_lock<std::mutex> lock(m_mu);
            m_independent_cv.wait(lock, [&] {
                return !m_independent_pending.empty() || !m_running.load(std::memory_order_acquire);
            });
            if (m_independent_pending.empty()) return;
            PendingList& next = m_independent_pending.front();
            ops = std::move(next.ops);
            arena = std::move(next.arena);
            gen = next.gen;
            m_independent_pending.pop_front();
            m_independent_busy = true;
            m_cv.notify_all();  // a submit() waiting for queue room
        }
        encode_list(*m_independent, ops, arena, gen, m_independent_busy);
    }
}

}  // namespace vitreo::graphics
