// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_cs_thread.cpp
/// @brief The immediate context's CS worker: the guest's immediate-context
///        calls are recorded on the calling thread and replayed, in order,
///        on one worker thread per device.
///
/// Sources: Learn, "Introduction to a Device in Direct3D 11" and "Immediate
/// and Deferred Rendering" (the immediate context is used by one thread at a
/// time; ID3D11Device methods are free-threaded), and the per-method pages
/// of ID3D11DeviceContext.
///
/// What the guest observes does not change:
///  - A recorded call returns void, or a value its contract fixes
///    (cs_slot_recorded lists them). Its effects happen when the worker
///    replays it through impl_ContextMethod, in call order, before any call
///    that could observe them: every other call drains the worker first and
///    then runs on the calling thread exactly as before (context_entry), and
///    so does every DXGI method of the device's objects (EntryLocks).
///  - The render targets read back (OMGetRenderTargets and the form with
///    UAVs) are answered without draining, from the queue's own account of
///    the views the recorded calls bind (follow_bound_outputs): Get returns
///    what the last Set left bound, whether or not that Set has run yet.
///  - A recorded call holds an internal reference (ref_count, never
///    public_refs) on every object it names -- the deferred recorder's rules
///    -- so AddRef/Release answer what they did, and a queued object lives
///    until its call has run.
///  - The worker never runs guest code. The references a replayed chunk
///    held are dropped on the calling thread (collect), and an object the
///    worker's replay destroys parks the interfaces SetPrivateDataInterface
///    stored (whose Release is a guest call) for the calling thread.
///  - A D3D10 device, a device with multithread protection on (its
///    Enter/Leave exclusion), and the global lock topology keep every call
///    on the calling thread.

#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"
#include "winapi/graphics/d3d11/d3d11_switches.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/cpu/state/cpu_state.hpp"

#include <pthread.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace vitreo::winapi::inline d3d11 {

namespace {

thread_local bool t_on_cs_worker = false;

/// The calls recorded for the worker. Each returns void, or a value its
/// contract fixes. Learn names the setters, draws, dispatches, clears,
/// copies and UpdateSubresource void; ExecuteCommandList, ClearState,
/// SetPredication, Begin/End, GenerateMips, ResolveSubresource,
/// CopyStructureCount, SetResourceMinLOD and the Discard* calls too.
[[nodiscard]] constexpr bool cs_slot_recorded(usize slot) {
    switch (slot) {
    // Setters.
    case 7: case 16: case 22: case 62: case 66: case 71:   // *SetConstantBuffers
    case 8: case 25: case 31: case 59: case 63: case 67:   // *SetShaderResources
    case 10: case 26: case 32: case 61: case 65: case 70:  // *SetSamplers
    case 119: case 120: case 121: case 122: case 123: case 124:  // ...1
    case 9: case 11: case 23: case 60: case 64: case 69:   // *SetShader
    case 17: case 43: case 18: case 19: case 24: case 30: case 36:
    case 33: case 34: case 35: case 37: case 44: case 45: case 68:
    case 110:  // ClearState
    // Commands.
    case 12: case 13: case 20: case 21: case 38: case 41:  // draws, Dispatch
    case 39: case 40: case 42:                             // indirect
    case 27: case 28:                                      // Begin, End
    case 54: case 117: case 118:     // GenerateMips, DiscardResource/View
    case 46: case 115: case 47:      // CopySubresourceRegion(1), CopyResource
    case 48: case 116:               // UpdateSubresource(1)
    case 49: case 50: case 51: case 52: case 53:  // CopyStructureCount, Clear*
    case 55: case 57: case 132: case 133:
    case 58:                         // ExecuteCommandList
        return true;
    default:
        return false;
    }
}

// Flush (slot 111) is not recorded: Learn (Flush) -- "Direct3D 11 defers
// the destruction of objects ... By calling Flush, you destroy any objects
// whose destruction was deferred" -- so it drains, which drops every
// reference queued calls held.

/// Calls that neither record nor read context state: they run on the
/// calling thread without draining (IUnknown, GetDevice, the private-data
/// methods, GetType, GetContextFlags).
[[nodiscard]] constexpr bool cs_slot_stateless(usize slot) {
    return slot <= 6 || slot == 112 || slot == 113;
}

constexpr usize kChunkCalls = 256;
/// A chunk is handed over early when the worker has nothing to do.
constexpr usize kIdleHandoffCalls = 24;
/// Chunks queued at most; the calling thread waits for the worker beyond.
constexpr usize kMaxPendingChunks = 16;

}  // namespace

/// One device's queue of recorded chunks and its worker thread.
class D3D11CsQueue {
public:
    using Chunk = D3D11Manager::DeferredRecording;

    D3D11CsQueue(D3D11Manager& manager, GuestAddr context)
        : m_manager(manager), m_context(context) {
        m_worker = std::thread([this] { run(); });
    }
    ~D3D11CsQueue() {
        {
            std::lock_guard<std::mutex> lock(m_mu);
            m_stop = true;
        }
        m_work_cv.notify_one();
        if (m_worker.joinable()) m_worker.join();
    }
    D3D11CsQueue(const D3D11CsQueue&) = delete;
    D3D11CsQueue& operator=(const D3D11CsQueue&) = delete;

    /// The open chunk the calling thread records into.
    [[nodiscard]] Chunk* open() {
        if (!m_open) {
            if (!m_pool.empty()) {
                m_open = std::move(m_pool.back());
                m_pool.pop_back();
            } else {
                m_open = m_manager.new_recording();
                m_open->calls.reserve(kChunkCalls);
                m_open->held_objects.reserve(2 * kChunkCalls);
                m_open->dedupe_holds = false;
            }
            m_open->replay_frame = m_manager.cs_new_replay_frame(*m_open);
            if (m_open->replay_frame == 0) {
                m_manager.release_recording(*m_open);
                m_pool.push_back(std::move(m_open));
                return nullptr;
            }
        }
        return m_open.get();
    }
    /// The dummy deferred context the recording rules take (they read it
    /// only for Begin/End, which cs_record_call records itself).
    [[nodiscard]] D3D11Manager::DeferredContext& rules_context() noexcept {
        return m_rules_context;
    }

    /// After a call was recorded into the open chunk.
    void recorded() {
        const usize calls = m_open->calls.size();
        if (calls >= kChunkCalls ||
            (calls >= kIdleHandoffCalls &&
             m_idle.load(std::memory_order_acquire))) {
            hand_off();
        }
    }

    /// The stream position of the call recorded last (1-based; every call
    /// recorded so far, handed over or open).
    [[nodiscard]] u64 position() const noexcept {
        return m_handed + (m_open ? m_open->calls.size() : 0u);
    }
    /// Wait until the worker has run the call at stream position @p at
    /// (and every one before it), without waiting for the rest.
    void wait_until_run(u64 at) {
        if (m_replayed.load(std::memory_order_acquire) >= at) return;
        if (at > m_handed) hand_off();
        std::unique_lock<std::mutex> lock(m_mu);
        m_idle_cv.wait(lock, [this, at] {
            return m_replayed.load(std::memory_order_relaxed) >= at;
        });
    }
    /// Begin / End of @p query recorded at the current position.
    void note_query(GuestAddr query) { m_query_at[query] = position(); }
    /// Where the last recorded Begin / End of @p query is (0: none queued).
    [[nodiscard]] u64 query_position(GuestAddr query) {
        const auto it = m_query_at.find(query);
        if (it == m_query_at.end()) return 0;
        if (it->second <= m_replayed.load(std::memory_order_acquire)) {
            m_query_at.erase(it);
            return 0;
        }
        return it->second;
    }

    /// The render targets, depth-stencil view and output-merger UAVs bound
    /// after every recorded call, or null when they are not known. The first
    /// question starts the account: a program that never asks pays nothing.
    [[nodiscard]] const D3D11Manager::BoundOutputs* outputs() noexcept {
        m_outputs_asked = true;
        return m_outputs ? &*m_outputs : nullptr;
    }
    /// The call at @p slot, with its arguments in @p m, is being recorded.
    void follow_outputs(Marshaler& m, usize slot) {
        if (m_outputs_asked) {
            m_manager.follow_bound_outputs(m, slot, m_context, m_outputs);
        }
    }

    /// DIAGNOSTIC (/tmp/vitreo-d3d11-cs-stats): why the calling thread
    /// waited, by slot, every 5 s.
    void note_drain(usize slot) {
        if (slot < m_drains.size()) ++m_drains[slot];
        ++m_drain_total;
        ++m_waits;
        if ((m_drain_total & 1023u) == 0) report();
    }
    void note_recorded_call() { ++m_recorded_total; }
    [[nodiscard]] u64 waits() const noexcept { return m_waits; }

    /// Everything recorded has run; its references are dropped here.
    /// Dropping them can run guest code (an object's last reference
    /// releases its SetPrivateDataInterface interfaces), which can call the
    /// context again: that is drained too.
    void drain() {
        // What drains can change the bindings itself (a swap chain's buffers,
        // a context state swapped in).
        m_outputs.reset();
        do {
            hand_off();
            {
                std::unique_lock<std::mutex> lock(m_mu);
                m_idle_cv.wait(lock, [this] {
                    return m_pending.empty() && !m_busy;
                });
            }
            collect();
        } while (m_open && !m_open->calls.empty());
    }

    /// Drop the references of the chunks the worker finished (calling
    /// thread only: dropping one can destroy an object, which can run guest
    /// code).
    void collect() {
        if (!m_done_any.load(std::memory_order_acquire)) return;
        std::vector<std::unique_ptr<Chunk>> done;
        {
            std::lock_guard<std::mutex> lock(m_mu);
            done.swap(m_done);
            m_done_any.store(false, std::memory_order_relaxed);
        }
        for (auto& chunk : done) {
            m_manager.release_recording(*chunk);
            chunk->calls.clear();
            if (m_pool.size() < kMaxPendingChunks + 2) {
                m_pool.push_back(std::move(chunk));
            }
        }
        m_manager.cs_release_parked();
    }

private:
    void hand_off() {
        if (!m_open || m_open->calls.empty()) return;
        m_handed += m_open->calls.size();
        {
            std::unique_lock<std::mutex> lock(m_mu);
            m_space_cv.wait(lock, [this] {
                return m_pending.size() < kMaxPendingChunks;
            });
            m_pending.push_back(std::move(m_open));
            m_idle.store(false, std::memory_order_release);
        }
        m_work_cv.notify_one();
    }

    void report() {
        static std::atomic<bool> marker{false};
        static std::atomic<u64> probes{0};
        if ((probes.fetch_add(1, std::memory_order_relaxed) & 7u) == 0) {
            marker.store(::access("/tmp/vitreo-d3d11-cs-stats", F_OK) == 0,
                         std::memory_order_relaxed);
        }
        if (!marker.load(std::memory_order_relaxed)) return;
        const auto now = std::chrono::steady_clock::now();
        if (now - m_report_at < std::chrono::seconds(5)) return;
        m_report_at = now;
        std::string line;
        for (usize slot = 0; slot < m_drains.size(); ++slot) {
            if (m_drains[slot] == 0) continue;
            line += " " + std::to_string(slot) + ":" +
                    std::to_string(m_drains[slot]);
        }
        std::fprintf(stderr,
                     "[d3d11-cs] recorded=%llu waits=%llu by slot:%s\n",
                     static_cast<unsigned long long>(m_recorded_total),
                     static_cast<unsigned long long>(m_drain_total),
                     line.c_str());
        m_drains.fill(0);
        m_drain_total = 0;
        m_recorded_total = 0;
    }

    void run() {
        t_on_cs_worker = true;
        (void)pthread_setname_np("D3D11 CS worker");
        std::unique_lock<std::mutex> lock(m_mu);
        for (;;) {
            m_work_cv.wait(lock, [this] { return m_stop || !m_pending.empty(); });
            if (m_pending.empty()) {
                if (m_stop) return;
                continue;
            }
            std::unique_ptr<Chunk> chunk = std::move(m_pending.front());
            m_pending.pop_front();
            m_busy = true;
            lock.unlock();
            m_space_cv.notify_one();
            m_manager.cs_replay_chunk(m_context, *chunk);
            const usize ran = chunk->calls.size();
            lock.lock();
            m_replayed.fetch_add(ran, std::memory_order_release);
            m_done.push_back(std::move(chunk));
            m_done_any.store(true, std::memory_order_release);
            m_busy = false;
            if (m_pending.empty()) {
                m_idle.store(true, std::memory_order_release);
            }
            // Drains wait for idle, wait_until_run for a position.
            m_idle_cv.notify_all();
        }
    }

    D3D11Manager& m_manager;
    const GuestAddr m_context;
    D3D11Manager::DeferredContext m_rules_context;
    // The calling thread's.
    std::unique_ptr<Chunk> m_open;
    std::vector<std::unique_ptr<Chunk>> m_pool;
    /// Calls handed to the worker so far.
    u64 m_handed{0};
    std::unordered_map<GuestAddr, u64> m_query_at;
    std::optional<D3D11Manager::BoundOutputs> m_outputs;
    bool m_outputs_asked{false};
    std::array<u64, 160> m_drains{};
    u64 m_drain_total{0};
    u64 m_waits{0};
    u64 m_recorded_total{0};
    std::chrono::steady_clock::time_point m_report_at{};
    // Shared, under m_mu.
    std::mutex m_mu;
    std::condition_variable m_work_cv;
    std::condition_variable m_idle_cv;
    std::condition_variable m_space_cv;
    std::deque<std::unique_ptr<Chunk>> m_pending;
    std::vector<std::unique_ptr<Chunk>> m_done;
    bool m_busy{false};
    bool m_stop{false};
    std::atomic<bool> m_idle{true};
    std::atomic<bool> m_done_any{false};
    /// Calls the worker has run so far.
    std::atomic<u64> m_replayed{0};
    std::thread m_worker;
};

bool D3D11Manager::on_cs_worker() noexcept { return t_on_cs_worker; }

void D3D11Manager::context_entry(Marshaler& m, usize slot) {
    const GuestAddr self = m.arg_ptr(0);
    InterfaceType type{};
    Device* const device = find_device(self, &type);
    d3d11::DeviceLocks* const locks =
        device != nullptr ? device->locks : nullptr;
    if (locks == nullptr || self != device->context_interface) {
        impl_ContextMethod(m, slot);
        return;
    }
    D3D11CsQueue* queue = locks->cs_queue.load(std::memory_order_acquire);
    if (queue != nullptr) queue->collect();
    const bool eligible = !locks->is_protected() && !device->d3d10_active &&
                          !device->d3d10_interfaces &&
                          graphics_locks::split_locks() &&
                          switches::d3d11::d3d11_cs_thread.enabled();
    const bool map_slot = slot == 14 || slot == 15;  // Map, Unmap
    if (eligible && (cs_slot_recorded(slot) || map_slot)) {
        if (queue == nullptr) {
            queue = new D3D11CsQueue(*this, self);
            locks->cs_queue.store(queue, std::memory_order_release);
        }
        DeferredRecording* const chunk = queue->open();
        const bool recorded =
            chunk != nullptr &&
            (slot == 14   ? cs_map_ring(m, self, *chunk)
             : slot == 15 ? cs_unmap_ring(m, *chunk)
                          : cs_record_call(m, slot, self, *chunk,
                                           queue->rules_context()));
        if (recorded) {
            // A Map / Unmap set its own return (S_OK, or void).
            if (!map_slot) m.set_return(0);
            if (slot == 27 || slot == 28) queue->note_query(m.arg_ptr(1));
            if (!map_slot) queue->follow_outputs(m, slot);
            queue->note_recorded_call();
            queue->recorded();
            return;
        }
    }
    if (queue != nullptr && eligible && slot == 29 && !m_cs_list_queued) {
        // GetData: the answer depends on the query's last Begin / End
        // having run, not on anything after it.
        if (const u64 at = queue->query_position(m.arg_ptr(1)); at != 0) {
            queue->note_drain(slot);
            queue->wait_until_run(at);
            queue->collect();
        }
        impl_ContextMethod(m, slot);
        return;
    }
    if (queue != nullptr && eligible && (slot == 89 || slot == 90)) {
        if (const BoundOutputs* const outputs = queue->outputs()) {
            get_bound_outputs(m, slot, *outputs);
            return;
        }
    }
    if (queue != nullptr && !cs_slot_stateless(slot)) {
        queue->note_drain(slot);
        queue->drain();
        m_cs_list_queued = false;
    }
    impl_ContextMethod(m, slot);
    // The calling thread's view of a ring buffer's mapping follows what
    // the Map / Unmap just did with the worker drained.
    if (queue != nullptr && map_slot) cs_sync_mapping(m.arg_ptr(1));
}

void D3D11Manager::cs_drain(d3d11::DeviceLocks* locks) {
    if (locks == nullptr) return;
    if (D3D11CsQueue* queue = locks->cs_queue.load(std::memory_order_acquire)) {
        queue->drain();
    }
}

void D3D11Manager::cs_drain_for_facet(GuestAddr facet) {
    Device* const device = find_device(facet);
    if (device == nullptr || facet == 0) return;
    // A deferred context's annotation facet belongs to that context, whose
    // calls do not order with the immediate context's.
    if (facet != device->annotation_interface &&
        facet != device->video_context_interface) {
        return;
    }
    cs_drain(device->locks);
}

void D3D11Manager::cs_drain_for_test(GuestAddr context) {
    if (Device* device = find_device(context)) cs_drain(device->locks);
}

bool D3D11Manager::cs_active_for_test(GuestAddr context) {
    Device* device = find_device(context);
    return device != nullptr && device->locks != nullptr &&
           device->locks->cs_queue.load(std::memory_order_acquire) != nullptr;
}

u64 D3D11Manager::cs_waits_for_test(GuestAddr context) {
    Device* device = find_device(context);
    if (device == nullptr || device->locks == nullptr) return 0;
    const D3D11CsQueue* const queue =
        device->locks->cs_queue.load(std::memory_order_acquire);
    return queue != nullptr ? queue->waits() : 0;
}

void D3D11Manager::cs_shutdown(d3d11::DeviceLocks* locks) {
    if (locks == nullptr) return;
    D3D11CsQueue* queue = locks->cs_queue.load(std::memory_order_acquire);
    if (queue == nullptr) return;
    queue->drain();
    locks->cs_queue.store(nullptr, std::memory_order_release);
    delete queue;
}

void D3D11Manager::cs_replay_chunk(GuestAddr context,
                                   const DeferredRecording& chunk) {
    // The records a replayed call looks up lock-free are not recycled while
    // it runs, as for any guest entry.
    m_object_table.pin();
    // One synthetic CPU for the chunk: a fresh one per call was ~9% of the
    // worker (CpuState's reset).
    cpu::CpuState cpu{};
    if (m_is_64bit) {
        cpu.init_long_mode();
    } else {
        cpu.init_protected_mode();
    }
    for (const RecordedCall& call : chunk.calls) {
        if (call.slot >= kCsMapState) {
            replay_recorded(context, call, chunk.replay_frame);
        } else {
            (void)replay_call_with(cpu, context, call, chunk.replay_frame);
        }
    }
    m_object_table.unpin();
}

void D3D11Manager::cs_release_parked() {
    std::vector<PrivateInterface> parked;
    {
        const d3d11::LeafLock::Guard lock(m_cs_parked_lock);
        if (m_cs_parked_interfaces.empty()) return;
        parked.swap(m_cs_parked_interfaces);
    }
    parked.clear();  // the guest Releases, on this (a guest) thread
}

}  // namespace vitreo::winapi::d3d11
