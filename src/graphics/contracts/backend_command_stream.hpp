// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file backend_command_stream.hpp
/// @brief GPU command-stream objects: completion, timestamp and occlusion handles, command lists, and timeline fences.

#include <vitreo/common.hpp>

#include <functional>

namespace vitreo::graphics {

/// Wait handle for GPU work submitted at a specific flush. Waiting must not
/// observe command buffers committed after this object was created.
class GpuCompletion {
public:
    virtual ~GpuCompletion() = default;
    [[nodiscard]] virtual bool wait() = 0;
    /// Whether this submission has finished, without waiting or submitting.
    /// Backends returning a pollable completion must override this.
    [[nodiscard]] virtual bool ready() const { return false; }
};

/// Exclusive CPU encoding scope. Destruction submits its remaining work without
/// waiting for the GPU. Existing shared resources and the backend queue remain
/// authoritative; implementations must preserve ordering with other producers.
class BackendImmediateExecution {
public:
    virtual ~BackendImmediateExecution() = default;
};

/// A point in the GPU command stream: D3D11 End on a TIMESTAMP, EVENT or
/// TIMESTAMP_DISJOINT query. It becomes ready once the GPU has finished every
/// command recorded before it; gpu_time_ns() is then the host-clock time, in
/// nanoseconds, at which it did. Polling never blocks and never submits.
class GpuTimestamp {
public:
    virtual ~GpuTimestamp() = default;
    [[nodiscard]] virtual bool ready() const = 0;
    /// Valid only once ready() has returned true.
    [[nodiscard]] virtual u64 gpu_time_ns() const = 0;
};

/// A GPU sample counter: the number of samples that passed the depth and
/// stencil tests in every render pass created with it
/// (BackendRenderPassDesc::occlusion_counter), summed across passes and
/// command buffers. D3D11 OCCLUSION / OCCLUSION_PREDICATE queries (D3D11.3
/// 20.4.6: "the number of samples that passed the depth and stencil tests")
/// open one per Begin/End interval, so overlapping brackets each sum exactly
/// the intervals they span. Metal counts it with a visibility result buffer in
/// MTLVisibilityResultModeCounting, which counts samples, not pixels.
class GpuOcclusionCounter {
public:
    virtual ~GpuOcclusionCounter() = default;
    /// The count. Valid only once the GPU has completed every pass that
    /// counted into it: recorded_generation().
    [[nodiscard]] virtual u64 samples() const = 0;
    /// The newest submission generation (GraphicsBackendDevice::
    /// recording_generation) holding an op -- a BeginPass or a draw -- of a
    /// render pass that counted into this counter, taken by the backend from
    /// the recording each op went into (last_recorded_generation) -- never a
    /// generation before it, and always one that is submitted once the
    /// recording is flushed. samples() is final once it has completed. A
    /// caller must not substitute a generation it read before creating the
    /// pass or recording the draw: another thread can submit in between, and
    /// the op then lands in the next one. 0 when no pass on the immediate stream has counted
    /// into it (none yet, or only passes captured into a command list, whose
    /// generation is not known when they are recorded).
    [[nodiscard]] virtual u64 recorded_generation() const = 0;
    /// The owner's promise that every pass that counted into this counter,
    /// including passes captured into a command list, has completed on the
    /// GPU and that none will run again (a Vulkan command buffer reset or
    /// freed out of the pending state). The backend may then reuse the
    /// counter's storage as soon as it is destroyed; without it, storage a
    /// captured pass counted into is never reused, since the generation the
    /// list will run in is not known.
    virtual void retire_completed() noexcept {}
    /// The command list that captured every pass counting into this counter
    /// has just been submitted by this thread, and is never submitted again:
    /// recorded_generation() is that submission's from now on, and the
    /// counter's storage is reused once it has completed.
    virtual void list_submitted() noexcept {}
};

/// GraphicsBackendDevice::draw_encode_counts.
struct BackendDrawEncodeCounts {
    u64 reopened{0};
    u64 dropped{0};
};

// =============================================================================
// Command lists
// =============================================================================
//
// The immediate path records operations into the backend's own stream and a
// worker replays them. A command list is the same recording given an identity: a
// frontend builds one, closes it, and submits it later -- possibly more than once.
//
// Two guest contracts want exactly this: `ID3D11Device::CreateDeferredContext`
// with `FinishCommandList`/`ExecuteCommandList`, and every D3D12
// `ID3D12GraphicsCommandList`. Both record without executing, which is the
// defining property -- nothing may reach the GPU until the list is submitted.
//
// Capture is per thread, because that is the threading contract both APIs state:
// a D3D11 deferred context and a D3D12 command list may each be recorded from one
// thread at a time. Two threads may therefore build two lists concurrently
// without either seeing the other's operations.

class BackendCommandList {
public:
    virtual ~BackendCommandList() = default;

    [[nodiscard]] virtual bool valid() const noexcept = 0;

    /// Direct this thread's recorded operations into this list instead of the
    /// backend's immediate stream. Refused if this thread is already capturing,
    /// or if the list is closed.
    [[nodiscard]] virtual bool begin_capture() = 0;
    /// Stop directing operations here. Refused if this thread is not capturing
    /// into this list.
    [[nodiscard]] virtual bool end_capture() = 0;

    /// Stop accepting operations. D3D11 `FinishCommandList`, D3D12 `Close`.
    [[nodiscard]] virtual bool close() = 0;
    [[nodiscard]] virtual bool is_closed() const noexcept = 0;
    /// Join the passes of this closed list now, on this thread, by the rules
    /// that submitting it applies: the submission then has little left to do
    /// on the thread that orders the lists. It changes no result, and a list
    /// submitted without it is joined then. Positions operation_count() gave
    /// before are no longer valid. Refused by an open list, by one captured
    /// relocated, and where a backend has nothing to do ahead.
    [[nodiscard]] virtual bool join_passes() { return false; }

    /// Discard the recording and accept operations again. D3D12 `Reset`.
    [[nodiscard]] virtual bool reset() = 0;

    /// Operations recorded so far. The way for a caller to tell an empty
    /// list from one that recorded nothing because recording was misdirected.
    [[nodiscard]] virtual usize operation_count() const noexcept = 0;

    /// Move the operations recorded from @p tail on to before operation
    /// @p before (positions operation_count() gave): work found necessary
    /// after the pass it must precede began. Refused by a closed list and by
    /// one captured relocated.
    [[nodiscard]] virtual bool move_tail(usize tail, usize before) {
        (void)tail;
        (void)before;
        return false;
    }

    // -- Relocated capture: D3D11 draws translated at record time -----------
    //
    // A D3D11 deferred context may translate a draw when it records it, but
    // the draw must see resources as they are when the list EXECUTES (Learn,
    // ExecuteCommandList / Immediate and Deferred Rendering: nothing recorded
    // takes effect before then). D3D11 renames buffer storage -- a
    // Map(WRITE_DISCARD) or an UpdateSubresource on either context, or an
    // upload earlier in the same list -- so the storage a buffer has at
    // record time is not the storage the draw must read. D3D12 and Vulkan do
    // no renaming, which is why their lists can capture storage as is.
    //
    // In a relocated capture every buffer binding of a draw is recorded as
    // a relocation: vertex, index, constant-buffer, structured-buffer,
    // indirect-argument, pixel-shader UAV buffer and UAV counter bindings
    // (the buffer object and the binding's offset), typed-buffer views
    // (shader-resource and UAV: the view, whose alias texture a rename
    // rebuilds) and descriptor tables (a snapshot of the table's words
    // whose buffer and typed-buffer slots are relocations of their own).
    // Nothing about the buffer is touched at capture -- no storage is
    // resolved, no pool slice pinned, no submission generation stamped. The
    // relocations are resolved, and the binds stamped with the generation
    // being recorded, when the ops are spliced into the stream
    // (GraphicsBackendDevice::splice_command_list); a table whose relocated
    // slots resolve is published into a fresh argument buffer then, never
    // patched in place. A UAV write is then recorded exactly as an
    // immediate draw's: in the draw's UAV bindings and the written half of
    // its residency, which the encoder orders later draws against. Textures
    // and states are captured as is: their storage is not renamed (a
    // DYNAMIC texture's is, and its frontend must not translate a draw that
    // binds one).
    //
    // Only render passes and their draws can be relocated. Any other
    // operation, and a draw binding what cannot be relocated (vertex
    // pulling, a GPU-side capture or statistics buffer, a persistent or
    // acceleration-structure table, tessellation or a mesh draw), fails the
    // capture: relocated_capture_failure() names why. The frontend then
    // discards what it captured (rollback) and replays the call at execute
    // instead.

    /// begin_capture, relocated. Refused as begin_capture is, and by a list
    /// that cannot relocate.
    [[nodiscard]] virtual bool begin_relocated_capture() { return false; }
    /// Repeat the tail's canonical, successful relocated draw. The backend
    /// may store its run length; every original GPU draw still executes.
    /// The frontend guarantees identical arguments and uninterrupted bindings;
    /// every buffer binding remains a relocation, never frozen native storage.
    /// False leaves the recording unchanged and requests normal translation.
    [[nodiscard]] virtual bool repeat_relocated_draw(usize begin, usize end) {
        (void)begin;
        (void)end;
        return false;
    }
    /// Extend the tail's canonical relocated GPU-sourced draw (an indirect
    /// draw) by one more draw whose argument record lies @p stride bytes
    /// after the previous repetition's, in the same buffer. The frontend
    /// guarantees uninterrupted bindings and the same argument buffer; every
    /// original GPU draw still executes, in order. False leaves the
    /// recording unchanged and requests normal translation.
    [[nodiscard]] virtual bool extend_relocated_indirect_draw(usize begin,
                                                              usize end,
                                                              u32 stride) {
        (void)begin;
        (void)end;
        (void)stride;
        return false;
    }

    /// Why this thread's relocated capture failed since it began, or null.
    [[nodiscard]] virtual const char* relocated_capture_failure()
        const noexcept {
        return "relocated capture is not supported";
    }
    /// Draws this thread's relocated capture recorded since it began.
    [[nodiscard]] virtual usize relocated_capture_draws() const noexcept {
        return 0;
    }
    /// Relocations recorded into this list.
    [[nodiscard]] virtual usize relocation_count() const noexcept { return 0; }
    /// Capacity hint before a relocated capture starts: room for about
    /// @p operations operations and @p relocations relocations, so appending
    /// does not move what was captured. Behaviour is unchanged either way.
    virtual void reserve_relocated(usize operations, usize relocations) {
        (void)operations;
        (void)relocations;
    }
    /// Discard operations [@p operations, operation_count()) and their
    /// relocations. False: no such point, or the list was spliced.
    [[nodiscard]] virtual bool rollback(usize operations) {
        (void)operations;
        return false;
    }
};

/// Scope guard for `begin_capture`/`end_capture`.
///
/// Forgetting `end_capture` would send every later operation on this thread into
/// a list nobody submits, so the work would silently never run. Prefer this to
/// calling the pair by hand.
class BackendCommandListCapture {
public:
    explicit BackendCommandListCapture(BackendCommandList* list)
        : m_list(list), m_active(list != nullptr && list->begin_capture()) {}
    ~BackendCommandListCapture() {
        if (m_active) (void)m_list->end_capture();
    }
    BackendCommandListCapture(const BackendCommandListCapture&) = delete;
    BackendCommandListCapture& operator=(const BackendCommandListCapture&) =
        delete;

    /// Whether capture actually started. False means operations are still going
    /// to the immediate stream.
    [[nodiscard]] bool active() const noexcept { return m_active; }

private:
    BackendCommandList* m_list;
    bool m_active;
};

// =============================================================================
// Timeline fences
// =============================================================================
//
// `GpuCompletion` waits for one submission. A timeline is different: a monotonic
// 64-bit counter that work signals and that other work -- on the GPU, on this CPU,
// or in another process -- waits on by value.
//
// Three guest contracts need exactly this and have none of it today:
// `ID3D11Device5::CreateFence` with `ID3D11DeviceContext4::Signal`/`Wait`, every
// `ID3D12Fence`, and cross-process resource handoff, where command-queue ordering
// does not cross the process boundary. Metal's `MTLSharedEvent` is a direct match
// and is shareable, which is why it backs all three.
//
// Ordering matters as much as the value. A signal enqueued between two draws must
// land between them, so signal and wait are recorded into the command stream
// rather than applied immediately; only the CPU-side operations act at once.

class BackendFence {
public:
    virtual ~BackendFence() = default;

    [[nodiscard]] virtual bool valid() const noexcept = 0;

    /// The highest value the timeline has reached.
    [[nodiscard]] virtual u64 completed_value() const = 0;

    /// Signal @p value once all work recorded before this call has completed.
    /// Recorded in order with draws and dispatches, not applied immediately.
    [[nodiscard]] virtual bool signal(u64 value) = 0;

    /// Make work recorded after this call wait until the timeline reaches
    /// @p value. Also recorded in order.
    [[nodiscard]] virtual bool wait_gpu(u64 value) = 0;

    /// Set the timeline from the CPU. `ID3D11Fence` has no such operation, but
    /// `ID3D12Fence::Signal` does, and a CPU signal is how a waiting GPU is
    /// released by the host. The value is SET, even below the current one
    /// (ID3D12Fence::Signal does; d12core_facts_probe).
    [[nodiscard]] virtual bool signal_cpu(u64 value) = 0;

    /// The GPU's half of a signal whose other half the CPU does later: work
    /// that waits for @p value on the GPU (wait_gpu, called after this) goes on
    /// once all work recorded before this call has completed, while
    /// completed_value and waits of the CPU reach it only with finish_signal.
    /// False: the GPU waits for finish_signal as well.
    [[nodiscard]] virtual bool signal_gpu(u64 value) {
        (void)value;
        return false;
    }
    /// The CPU's half, once the work before signal_gpu(@p value) has
    /// completed.
    [[nodiscard]] virtual bool finish_signal(u64 value) { return signal_cpu(value); }

    /// Block the calling thread until the timeline reaches @p value, or the
    /// timeout elapses. Returns whether the value was reached.
    [[nodiscard]] virtual bool wait_cpu(u64 value, u64 timeout_ns) = 0;

    /// Run @p fn once the timeline reaches @p value: possibly on the calling
    /// thread before this returns when it already has, otherwise on a backend
    /// thread. @p fn runs at most once, must not block, and may be dropped
    /// unrun if the fence is destroyed first, so it must own whatever it
    /// touches. Nothing is submitted: a waiter whose value depends on
    /// recorded work submits it first (GraphicsBackendDevice::flush). One
    /// registration per wait, never per command. False for an invalid fence.
    [[nodiscard]] virtual bool notify_at(u64 value,
                                         std::function<void()> fn) const = 0;
};

} // namespace vitreo::graphics
