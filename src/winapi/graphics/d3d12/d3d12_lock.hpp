// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d12_lock.hpp
/// @brief The D3D12 frontend lock: shared for the calls D3D12 lets run side
/// by side, exclusive for the rest.
///
/// Learn ("Design philosophy of command queues and command lists"): "each
/// command list is not free-threaded; however, multiple command lists can be
/// recorded concurrently", and "any thread may submit a command list to any
/// command queue at any time, and the runtime will automatically serialize
/// submission". ID3D12Device is free-threaded; descriptor creation writes
/// only the destination descriptor.
///
/// The lock map (Frontend::method decides the mode per slot, lock_mode()):
///
/// - EXCLUSIVE: every call that creates, destroys, references or changes an
///   object other than the one command list it records into -- creation,
///   AddRef/Release/QueryInterface, private data, Map, ID3D12Fence methods,
///   swap chains, tile mappings, and every manager entry point.
///   Holding it, a thread owns every object, map and pool of the frontend.
/// - RECORDING: command-list recording (every ID3D12GraphicsCommandList
///   slot from GetType on) and ID3D12CommandAllocator::Reset. This has shared
///   lifetime protection, and may also run during an explicit recording-only
///   window held by an exclusive owner. It cannot touch replay/backend state.
/// - SHARED: the descriptor writes
///   (Create*View, CreateSampler*, CopyDescriptors*), the descriptor-heap and
///   GPU-VA getters, ExecuteCommandLists, and queue Signal / Wait while no
///   Present or tile mapping is queued behind a fence on any queue
///   (Frontend::m_exclusive_queue_ops; those run under the exclusive lock,
///   they own swap-chain and tile state). Under it the object table and
///   the CPU/GPU heap and VA maps are read-only (they change only under the
///   exclusive lock), and what each shared call writes has its own owner:
///     * a command list's state and Recording: the one thread recording it
///       (the D3D12 contract above);
///     * CommandAllocator::recording_lists: atomic;
///     * descriptor records: the thread that holds their slots' bits
///       (DescriptorSlotGroup::hold), which the replay's window resolve also
///       takes while it copies them; writers of different slots never wait
///       for each other (Learn: descriptors may be written from any thread,
///       never one descriptor from two at once). The slots left to resolve
///       are atomic bits in the same group, taken by the replay owner;
///     * Device::removed_reason: atomic, its transition under
///       Frontend::m_remove_mutex;
///     * all replay state (ReplayResources, heap-window mirrors, pipeline
///       variants, typed views, acceleration structures, queue pending
///       work, fence submission and timelines): Frontend::m_replay_mutex,
///       held for the whole of a shared ExecuteCommandLists / Signal / Wait
///       (one backend queue: submissions are ordered there anyway). An
///       exclusive holder excludes every replay and does not take it.
///   MakeResident and Evict only look their objects up, and
///   EnqueueMakeResident signals its fence as Fence Signal does: shared.
///   Resource GetDesc also runs shared: its description is immutable after
///   creation, and the shared hold protects the resource's lifetime.
///   Fence GetCompletedValue runs shared with m_remove_mutex, protecting
///   its backend pointer from replacement and the device-removal transition.
///   So does Fence SetEventOnCompletion: it arms the GPU event bridge (its
///   own lock) on that backend, and a lowering Signal rebinds the armed
///   events under the same mutex; with a NULL event it flushes the backend
///   under m_replay_mutex and waits with the hold given up. Heap and
///   CommandQueue GetDesc run shared: both descriptions are fixed at
///   creation. A Present the submission thread shows runs there like a
///   submission (shared, with m_replay_mutex), unless its queue is held
///   behind a fence wait or exclusive work has waited for some Presents
///   (Frontend::tidy_due). CreateHeap, CreateCommittedResource and
///   CreatePlacedResource
///   run shared in their ordinary forms: the new object and its GPU VA range
///   are staged (m_staged_objects, m_staged_va_ranges) until the next
///   exclusive caller merges them. So do the pipeline creations
///   (CreateGraphicsPipelineState, CreateComputePipelineState,
///   CreatePipelineState), whose translation holds no lock at all, and
///   ID3D12PipelineLibrary's calls, which take the library's own mutex.
///   Each exclusive call made while a replay holds the lock
///   waits for that replay, and its raised writer flag holds back every
///   recording thread meanwhile, so calls a game makes every frame stay
///   off the exclusive path when they can.
///
/// Readers announce themselves in one of kSlots cache-line counters (no
/// shared cache line between recording threads); a writer raises a flag,
/// then waits for every counter to drain. A reader that sees the flag steps
/// back and waits for admission. The writer may explicitly admit Recording
/// callers while retaining its reservation, then closes admission and drains
/// them before resuming frontend mutations. All modes are recursive per thread (a guest
/// callback made under the lock may call back in): a nested acquisition is
/// a depth count, a shared request under an exclusive hold is satisfied by
/// it, and an exclusive request under a shared hold upgrades the hold
/// (counted in upgrades(): no frontend path does it today).
/// A writer draining existing readers can also admit Recording callers for
/// a bounded interval. It closes admission and drains all remaining readers
/// before touching frontend state.
///
/// A Signal from any thread must be able to end a blocking fence wait, as on
/// Windows: the wait gives the calling thread's whole hold up, at any depth
/// (suspend(), FrontendWaitUnlock), and guest code that may block never runs
/// under the lock (Frontend::call_guest_unlocked).

#include "vitreo/wait_trace.hpp"
#include <vitreo/common.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace vitreo::winapi::inline d3d12 {

/// A mutex around sections far shorter than a sleep and a wake-up: a waiter
/// polls a few microseconds before it sleeps. A std::mutex waiter sleeps at
/// once, and every release then pays for the wake-up, so threads that meet on
/// one queue up behind it.
class BriefMutex {
public:
    void lock() {
        for (int attempt = 0; attempt < kPolls; ++attempt) {
            if (m_mutex.try_lock()) return;
            for (int pause = 0; pause <= attempt; ++pause) relax();
        }
        m_mutex.lock();
    }
    [[nodiscard]] bool try_lock() { return m_mutex.try_lock(); }
    void unlock() { m_mutex.unlock(); }

private:
    static constexpr int kPolls = 16;
    static void relax() {
#if defined(__aarch64__)
        __asm__ __volatile__("isb");
#endif
    }
    std::mutex m_mutex;
};

class FrontendRwLock {
public:
    enum class Mode : u8 { None, Recording, Shared, Exclusive };

    FrontendRwLock();
    explicit FrontendRwLock(std::chrono::microseconds recording_drain_window)
        : m_recording_drain_window(recording_drain_window) {}
    FrontendRwLock(const FrontendRwLock&) = delete;
    FrontendRwLock& operator=(const FrontendRwLock&) = delete;

    /// Acquire in @p mode (recursively). Returns true when the calling
    /// thread had to wait for another holder.
    bool lock(Mode mode);
    void unlock();

    /// A hold try_lock_shared() took. Null: it took none.
    struct Brief {
        void* thread{nullptr};
        std::atomic<u32>* readers{nullptr};
        explicit operator bool() const noexcept { return thread != nullptr; }
    };
    /// Acquire in Shared or Recording mode for a thread that has no hold, or
    /// do nothing when it has one or would have to wait.
    [[nodiscard]] Brief try_lock_shared(Mode mode);
    void unlock_shared(Brief brief);

    /// The calling thread's hold: its depth and mode (None at depth 0).
    [[nodiscard]] u32 depth() const;
    [[nodiscard]] Mode mode() const;

    /// Drop the calling thread's hold entirely if it is exactly one deep,
    /// returning its mode (None: not dropped, the hold is deeper or absent).
    Mode release_if_outermost();
    /// Retake a hold release_if_outermost dropped.
    bool reacquire(Mode mode);

    /// The calling thread's whole hold, as suspend() dropped it.
    struct Suspended {
        Mode mode{Mode::None};
        u32 depth{0};
    };
    /// Drop the calling thread's hold whatever its depth (a blocking wait
    /// that another thread's call under this lock must be able to end).
    Suspended suspend();
    /// Retake a hold suspend() dropped, at its depth. Returns true when the
    /// calling thread had to wait for another holder.
    bool resume(Suspended held);

    /// An outer exclusive owner may admit independent command-list recording
    /// while retaining its writer reservation. Other readers and all writers
    /// remain excluded. Closing drains admitted recorders before returning.
    bool begin_recording_window();
    void end_recording_window();

    /// Exclusive requests made under a shared hold (see the file comment).
    [[nodiscard]] u64 upgrades() const noexcept {
        return m_upgrades.load(std::memory_order_relaxed);
    }

private:
    static constexpr usize kSlots = 32;
    struct alignas(128) Slot {
        std::atomic<u32> readers{0};
    };

    bool acquire_shared(bool recording);
    bool acquire_exclusive();
    void release_shared();
    void release_exclusive();
    [[nodiscard]] bool drained() const;
    void notify_writer();

    Slot m_slots[kSlots];
    std::atomic<bool> m_writer{false};
    std::atomic<bool> m_recording_window{false};
    std::mutex m_admission_mutex;
    diagnostics::wait_trace::Condition<std::condition_variable> m_admission_cv{
        diagnostics::wait_trace::Kind::HostLock};
    void notify_readers();
    /// Held by the exclusive owner for its whole hold.
    std::mutex m_writer_mutex;
    /// The writer's wait for readers to drain.
    std::mutex m_drain_mutex;
    diagnostics::wait_trace::Condition<std::condition_variable> m_drain_cv{
        diagnostics::wait_trace::Kind::HostLock};
    std::chrono::microseconds m_recording_drain_window;
    std::atomic<u64> m_upgrades{0};
};

}  // namespace vitreo::winapi::d3d12
