// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_device_submission.mm
/// @brief MetalDevice command lists, fences and the submission timeline

#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/CAMetalLayer.h>
#include "metal_device.hpp"
#include "graphics/common/diagnostic_path.hpp"
#include "graphics/common/frame_profile.hpp"
#include "graphics/metal/metal_buffer.hpp"
#include "graphics/metal/metal_backend_buffer.hpp"
#include "graphics/metal/metal_swapchain.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/metal/metal_tiled.hpp"
#include "graphics/metal/metal_gpu_profile.hpp"
#include "graphics/contracts/delta_record.hpp"
#include "graphics/contracts/slim_record.hpp"
#include <vitreo/ab_cycle.hpp>

#include <atomic>
#include <cmath>
#include <chrono>
#include "graphics/metal/metal_texture.hpp"
#include "graphics/metal/metal_shared_resource.hpp"
#include "core/memory/host_memory_floor.hpp"

#include <mach/mach.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <limits>
#include <memory>
#include <map>
#include <unordered_map>
#include <utility>
#include <mutex>
#include <thread>
#include <deque>
#include <unistd.h>
#include <condition_variable>
#include <vector>

using namespace vitreo;

namespace vitreo::graphics {

namespace {

/// A command list over one of the submit queue's recordings.
///
/// The queue owns the operations because `Op` is private to it; this is the
/// guest-facing identity and the state machine around it.
class MetalBackendCommandList final : public BackendCommandList {
public:
    MetalBackendCommandList() {
        m_id = MetalSubmitQueue::instance().create_command_list(&m_access);
    }

    ~MetalBackendCommandList() override {
        if (m_id != 0) MetalSubmitQueue::instance().destroy_command_list(m_id);
    }

    [[nodiscard]] bool valid() const noexcept override { return m_id != 0; }

    [[nodiscard]] bool begin_capture() override {
        if (m_id == 0 || m_closed) return false;
        return MetalSubmitQueue::instance().begin_capture(m_id, m_access);
    }

    [[nodiscard]] bool end_capture() override {
        if (m_id == 0) return false;
        return MetalSubmitQueue::instance().end_capture(m_id);
    }

    [[nodiscard]] bool close() override {
        if (m_id == 0 || m_closed) return false;
        // Closing while still capturing would leave the thread appending into a
        // list that no longer accepts operations.
        if (!MetalSubmitQueue::instance().end_capture(m_id)) {
            // Not capturing on this thread, which is the normal case.
        }
        m_closed = true;
        return true;
    }

    [[nodiscard]] bool is_closed() const noexcept override { return m_closed; }

    [[nodiscard]] bool join_passes() override {
        return m_id != 0 && m_closed && MetalSubmitQueue::instance().join_command_list_passes(m_id, m_access);
    }

    [[nodiscard]] bool reset() override {
        if (m_id == 0) return false;
        MetalSubmitQueue::instance().reset_command_list(m_id);
        m_closed = false;
        return true;
    }

    [[nodiscard]] usize operation_count() const noexcept override {
        if (m_id == 0) return 0;
        return MetalSubmitQueue::instance().command_list_size(m_id, m_access);
    }

    [[nodiscard]] bool move_tail(usize tail, usize before) override {
        if (m_id == 0 || m_closed) return false;
        return MetalSubmitQueue::instance().move_command_list_tail(m_id, m_access, tail, before);
    }

    [[nodiscard]] bool begin_relocated_capture() override {
        if (m_id == 0 || m_closed) return false;
        return MetalSubmitQueue::instance().begin_relocated_capture(m_id, m_access);
    }
    [[nodiscard]] bool repeat_relocated_draw(usize begin, usize end) override {
        if (m_id == 0 || m_closed) return false;
        return MetalSubmitQueue::instance().repeat_relocated_draw(m_id, m_access,
                                                                  begin, end);
    }
    [[nodiscard]] bool extend_relocated_indirect_draw(usize begin, usize end,
                                                      u32 stride) override {
        if (m_id == 0 || m_closed || stride == 0) return false;
        return MetalSubmitQueue::instance().repeat_relocated_draw(
            m_id, m_access, begin, end, stride);
    }
    [[nodiscard]] const char* relocated_capture_failure()
        const noexcept override {
        return MetalSubmitQueue::relocated_capture_failure();
    }
    [[nodiscard]] usize relocated_capture_draws() const noexcept override {
        return MetalSubmitQueue::relocated_capture_draws();
    }
    [[nodiscard]] usize relocation_count() const noexcept override {
        if (m_id == 0) return 0;
        return MetalSubmitQueue::instance().command_list_relocations(m_id);
    }
    void reserve_relocated(usize operations, usize relocations) override {
        if (m_id == 0 || m_closed) return;
        MetalSubmitQueue::instance().reserve_command_list(m_id, m_access,
                                                          operations, relocations);
    }
    [[nodiscard]] bool rollback(usize operations) override {
        if (m_id == 0) return false;
        return MetalSubmitQueue::instance().rollback_command_list(m_id,
                                                                  operations);
    }

    [[nodiscard]] MetalSubmitQueue::CommandListId id() const noexcept {
        return m_id;
    }

private:
    MetalSubmitQueue::CommandListAccess m_access;
    MetalSubmitQueue::CommandListId m_id{0};
    bool m_closed{false};
};

/// A timeline fence on MTLSharedEvent.
///
/// Signal and wait are RECORDED into the command stream so they order against the
/// draws around them; only the CPU-side operations act immediately. A signal
/// applied straight to `signaledValue` would be observed before the work it is
/// meant to follow, which is the whole thing a fence exists to prevent.
///
/// The GPU goes on from a wait for an MTLSharedEvent over 100 us after another
/// command buffer signalled it, and is idle until then if it has nothing else
/// to do; from one for an MTLEvent, which the CPU can neither read nor signal,
/// within a microsecond (M4 Pro). So the GPU signals both, and waits for the
/// MTLEvent wherever the signal it waits for is one of its own.
class MetalBackendFence final : public BackendFence {
public:
    MetalBackendFence(void* device, u64 initial_value) {
        @autoreleasepool {
            id<MTLSharedEvent> event =
                [(__bridge id<MTLDevice>)device newSharedEvent];
            if (event == nil) return;
            event.signaledValue = initial_value;
            m_event = (__bridge_retained void*)event;
            m_gpu_event = (__bridge_retained void*)[(__bridge id<MTLDevice>)device newEvent];
        }
    }

    ~MetalBackendFence() override {
        if (m_gpu_event != nullptr) CFRelease(m_gpu_event);
        if (m_event != nullptr) CFRelease(m_event);
    }

    [[nodiscard]] bool valid() const noexcept override {
        return m_event != nullptr;
    }

    [[nodiscard]] u64 completed_value() const override {
        if (m_event == nullptr) return 0;
        @autoreleasepool {
            return static_cast<u64>(
                ((__bridge id<MTLSharedEvent>)m_event).signaledValue);
        }
    }

    [[nodiscard]] bool signal(u64 value) override {
        if (m_event == nullptr) return false;
        (void)signal_gpu(value);
        MetalSubmitQueue::instance().record_signal_fence(m_event, value);
        return true;
    }

    [[nodiscard]] bool signal_gpu(u64 value) override {
        if (m_gpu_event == nullptr) return false;
        MetalSubmitQueue::instance().record_signal_fence(m_gpu_event, value);
        // Only now may a wait rely on it.
        std::lock_guard<std::mutex> lock(m_mutex);
        m_gpu_signals = std::max(m_gpu_signals, value);
        return true;
    }

    [[nodiscard]] bool wait_gpu(u64 value) override {
        if (m_event == nullptr) return false;
        void* event = m_event;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (value <= m_gpu_signals && completed_value() < value &&
                !diagnostics::ab_cycle_off("fence-events")) {
                event = m_gpu_event;
                m_gpu_waits = std::max(m_gpu_waits, value);
            }
        }
        if (frame_profile::enabled()) [[unlikely]] {
            frame_profile::note_internal(event == m_event ? "fence-wait:shared-event" : "fence-wait:event");
        }
        MetalSubmitQueue::instance().record_wait_fence(event, value);
        return true;
    }

    [[nodiscard]] bool signal_cpu(u64 value) override { return raise(value, true); }
    [[nodiscard]] bool finish_signal(u64 value) override { return raise(value, false); }

    [[nodiscard]] bool wait_cpu(u64 value, u64 timeout_ns) override {
        if (m_event == nullptr) return false;
        @autoreleasepool {
            id<MTLSharedEvent> event = (__bridge id<MTLSharedEvent>)m_event;
            if (static_cast<u64>(event.signaledValue) >= value) return true;
            // The GPU cannot reach the value while the work that signals it is
            // still sitting in the recording, so submit first. `submit()` and not
            // `drain()`: drain waits for GPU completion, which deadlocks the
            // legitimate case of a GPU wait released by a later CPU signal.
            (void)MetalSubmitQueue::instance().submit();
            const u64 timeout_ms = timeout_ns / 1000000ull;
            return [event waitUntilSignaledValue:value
                                       timeoutMS:timeout_ms == 0 && timeout_ns > 0
                                                     ? 1u
                                                     : timeout_ms];
        }
    }

    [[nodiscard]] bool notify_at(u64 value,
                                 std::function<void()> fn) const override {
        if (m_event == nullptr || !fn) return false;
        @autoreleasepool {
            id<MTLSharedEvent> event = (__bridge id<MTLSharedEvent>)m_event;
            // The block owns its copy of the callback, and captures neither
            // the event nor this fence: a notification that never fires is
            // released with the event without keeping either alive.
            const std::function<void()> callback = std::move(fn);
            [event notifyListener:(__bridge MTLSharedEventListener*)
                                      fence_listener()
                          atValue:value
                            block:^(id<MTLSharedEvent>, uint64_t) {
                              callback();
                            }];
        }
        return true;
    }

private:
    /// @p ahead: possibly before the GPU's own signal of a value it waits for.
    [[nodiscard]] bool raise(u64 value, bool ahead) {
        if (m_event == nullptr) return false;
        @autoreleasepool {
            id<MTLSharedEvent> event = (__bridge id<MTLSharedEvent>)m_event;
            std::lock_guard<std::mutex> lock(m_mutex);
            // An MTLSharedEvent never runs backwards: a lower value would be
            // ignored, so it is refused, and a frontend whose API lowers a
            // fence (ID3D12Fence::Signal) replaces the timeline instead.
            const u64 before = static_cast<u64>(event.signaledValue);
            if (value < before) return false;
            event.signaledValue = value;
            if (ahead && m_gpu_waits > before) signal_ahead((__bridge id<MTLEvent>)m_gpu_event, value);
        }
        return true;
    }

    /// Have the GPU signal @p event from a command queue nothing else uses, so
    /// behind no other work. Its own signal of a lower value then does nothing.
    static void signal_ahead(id<MTLEvent> event, u64 value) {
        static void* const queue = (__bridge_retained void*)[
            (__bridge id<MTLDevice>)MetalDevice::instance().device_ptr() newCommandQueue];
        id<MTLCommandBuffer> buffer = [(__bridge id<MTLCommandQueue>)queue commandBuffer];
        [buffer encodeSignalEvent:event value:value];
        [buffer addCompletedHandler:^(id<MTLCommandBuffer>) {
          (void)event;  // kept until then
        }];
        [buffer commit];
    }

    /// One listener, on its own serial queue, for every fence of the process.
    /// Retained for the process lifetime: a block may fire during teardown.
    [[nodiscard]] static void* fence_listener() {
        static void* const listener = [] {
            dispatch_queue_t queue = dispatch_queue_create(
                "dev.vitreo.fence-notify", DISPATCH_QUEUE_SERIAL);
            return (__bridge_retained void*)[[MTLSharedEventListener alloc]
                initWithDispatchQueue:queue];
        }();
        return listener;
    }

    void* m_event{nullptr};
    void* m_gpu_event{nullptr};  ///< id<MTLEvent>
    std::mutex m_mutex;          ///< the two values, against raise
    u64 m_gpu_signals{0};        ///< the highest value recorded for the GPU to signal
    u64 m_gpu_waits{0};          ///< the highest one waited for through m_gpu_event
};

} // namespace

bool MetalDevice::supports_command_lists() const noexcept {
    return available();
}

std::unique_ptr<BackendCommandList> MetalDevice::create_command_list() {
    if (!available()) return nullptr;
    auto list = std::make_unique<MetalBackendCommandList>();
    if (!list->valid()) return nullptr;
    return list;
}

bool MetalDevice::submit_command_list(BackendCommandList* list) {
    if (!available() || list == nullptr || !list->valid()) return false;
    // A list must be closed before it runs. D3D11 hands one back only from
    // FinishCommandList and D3D12 requires Close, so submitting an open one is a
    // caller error -- and an open list may still be mid-recording.
    if (!list->is_closed()) return false;
    auto* metal = static_cast<MetalBackendCommandList*>(list);
    return MetalSubmitQueue::instance().submit_command_list(metal->id());
}

bool MetalDevice::submit_command_list_once(BackendCommandList* list) {
    if (!available() || list == nullptr || !list->valid()) return false;
    if (!list->is_closed()) return false;
    auto* metal = static_cast<MetalBackendCommandList*>(list);
    return MetalSubmitQueue::instance().submit_command_list(metal->id(), /*once=*/true);
}

void* MetalDevice::buffer_storage_for_test(const BackendBuffer& buffer) {
    return static_cast<const MetalBackendBuffer&>(buffer).native_handle();
}

u64 MetalDevice::buffer_storage_gen_for_test(const BackendBuffer& buffer) {
    return static_cast<const MetalBackendBuffer&>(buffer)
        .storage_gen_for_test();
}

void MetalDevice::note_buffer_bind_for_test(const BackendBuffer& buffer) {
    static_cast<const MetalBackendBuffer&>(buffer).note_gpu_bind();
}

bool MetalDevice::supports_relocated_capture() const noexcept {
    return available();
}

bool MetalDevice::can_splice_command_list() const noexcept {
    return available() && !MetalSubmitQueue::thread_capturing();
}

bool MetalDevice::splice_command_list(BackendCommandList* list, usize begin,
                                      usize end) {
    if (!available() || list == nullptr || !list->valid() ||
        !list->is_closed()) {
        return false;
    }
    auto* metal = static_cast<MetalBackendCommandList*>(list);
    return MetalSubmitQueue::instance().splice_captured(metal->id(), begin,
                                                        end);
}

bool MetalDevice::supports_fences() const noexcept { return available(); }

std::unique_ptr<BackendFence> MetalDevice::create_fence(u64 initial_value) {
    if (!available()) return nullptr;
    auto fence = std::make_unique<MetalBackendFence>(native_device(),
                                                     initial_value);
    if (!fence->valid()) return nullptr;
    return fence;
}

bool MetalDevice::wants_early_submit() const {
    if (!available()) return false;
    auto& queue = MetalSubmitQueue::instance();
    if (queue.independent_queue() != nullptr) return queue.stream_lists_in_flight() <= 1;
    // recording_generation() is the last submission + 1; everything up to
    // completed_generation() has retired. At most one list left in flight:
    // the GPU will be idle once it finishes, unless more is submitted.
    const u64 submitted = queue.recording_generation() - 1;
    return submitted - queue.completed_generation() <= 1;
}

void MetalDevice::flush() {
    if (!available()) return;
    // Learn, ID3D11DeviceContext::Flush: "Sends queued-up commands in the
    // command buffer to the GPU." It does not wait for them. GetData without
    // D3D11_ASYNC_GETDATA_DONOTFLUSH is the same submit (the poll loop then
    // sees S_FALSE until the GPU retires the query). A caller that must
    // observe completion uses flush_completion()/wait_generation. This used
    // to drain() the whole GPU, which hid a CPU/GPU race in DISCARD renaming
    // and cost ~40% of menu frame rate (the render thread sat in drain()
    // under the device lock).
    (void)MetalSubmitQueue::instance().submit();
}

namespace {

class MetalGenerationCompletion final : public GpuCompletion {
public:
    explicit MetalGenerationCompletion(u64 generation)
        : m_generation(generation) {}
    bool wait() override {
        return MetalSubmitQueue::instance().wait_for_generation(m_generation);
    }
    bool ready() const override {
        return MetalSubmitQueue::instance().completed_generation() >= m_generation;
    }

private:
    u64 m_generation{0};
};

/// Work of the independent stream up to a generation, whatever the shared
/// stream still runs.
class MetalIndependentCompletion final : public GpuCompletion {
public:
    explicit MetalIndependentCompletion(u64 generation) : m_generation(generation) {}
    bool wait() override {
        return MetalSubmitQueue::instance().wait_for_independent(m_generation);
    }
    bool ready() const override {
        return MetalSubmitQueue::instance().independent_complete(m_generation);
    }

private:
    u64 m_generation{0};
};

} // namespace

GraphicsBackendDevice::QueueWork MetalDevice::set_queue_work(QueueWork work) {
    using Work = MetalSubmitQueue::Work;
    if (!available()) return QueueWork::None;
    const Work previous = MetalSubmitQueue::instance().set_work(
        work == QueueWork::Independent ? Work::Independent
        : work == QueueWork::Shared    ? Work::Queue
                                       : Work::None);
    return previous == Work::Independent ? QueueWork::Independent
           : previous == Work::Queue     ? QueueWork::Shared
                                         : QueueWork::None;
}

void MetalDevice::join_independent_work() {
    if (available()) MetalSubmitQueue::instance().join_independent();
}

std::unique_ptr<BackendImmediateExecution> MetalDevice::begin_immediate_execution() {
    if (!available()) return nullptr;
    return MetalSubmitQueue::instance().begin_immediate();
}

std::shared_ptr<GpuCompletion> MetalDevice::flush_completion() {
    if (!available()) {
        return nullptr;
    }
    auto& queue = MetalSubmitQueue::instance();
    if (queue.immediate_on_this_thread()) return queue.flush_immediate();
    if (MetalSubmitQueue::work() == MetalSubmitQueue::Work::Independent) {
        return std::make_shared<MetalIndependentCompletion>(queue.submit_independent());
    }
    const u64 generation = queue.submit();
    return std::make_shared<MetalGenerationCompletion>(generation);
}

namespace {

class MetalGpuTimestamp final : public GpuTimestamp {
public:
    explicit MetalGpuTimestamp(std::shared_ptr<MetalTimestampCell> cell)
        : m_cell(std::move(cell)) {}
    bool ready() const override {
        return m_cell->done.load(std::memory_order_acquire);
    }
    u64 gpu_time_ns() const override {
        return m_cell->gpu_ns.load(std::memory_order_relaxed);
    }

private:
    std::shared_ptr<MetalTimestampCell> m_cell;
};

} // namespace

std::shared_ptr<GpuTimestamp> MetalDevice::record_timestamp() {
    if (!available()) return nullptr;
    auto cell = std::make_shared<MetalTimestampCell>();
    MetalSubmitQueue::instance().record_timestamp(cell);
    return std::make_shared<MetalGpuTimestamp>(std::move(cell));
}

u64 MetalDevice::last_recorded_generation() {
    return MetalSubmitQueue::last_recorded_generation();
}

BackendDrawEncodeCounts MetalDevice::draw_encode_counts() const {
    const auto& queue = MetalSubmitQueue::instance();
    return {queue.draws_reopened(), queue.draws_dropped()};
}

u64 MetalDevice::recording_generation() {
    // Captured work joins the immediate stream only when the command list
    // is executed, at a generation not known yet.
    if (!available() || MetalSubmitQueue::thread_capturing()) return 0;
    return MetalSubmitQueue::instance().recording_generation();
}

bool MetalDevice::generation_complete(u64 generation) {
    if (!available() || generation == 0) return false;
    return MetalSubmitQueue::instance().completed_generation() >= generation;
}

bool MetalDevice::wait_generation(u64 generation) {
    if (!available()) return false;
    if (generation == 0) return wait_idle();
    auto& queue = MetalSubmitQueue::instance();
    if (queue.completed_generation() >= generation) return true;
    // submit() hands over the recording (if any) and returns the newest
    // submitted generation. A generation above it was never given work --
    // the recording it named was empty -- so everything up to the newest
    // submission is all there is to wait for.
    const u64 submitted = queue.submit();
    return queue.wait_for_generation(std::min(generation, submitted));
}

bool MetalDevice::wait_idle() {
    if (!available()) return false;
    MetalSubmitQueue::instance().drain();
    @autoreleasepool {
        for (void* native : {m_command_queue, MetalSubmitQueue::instance().independent_queue()}) {
            if (native == nullptr) continue;
            id<MTLCommandBuffer> command = [(__bridge id<MTLCommandQueue>)native commandBuffer];
            if (command == nil) return false;
            [command commit];
            [command waitUntilCompleted];
            if (command.status != MTLCommandBufferStatusCompleted) return false;
        }
        return true;
    }
}

} // namespace vitreo::graphics
