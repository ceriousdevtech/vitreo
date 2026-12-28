// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file gpu_access.hpp
/// @brief What recorded work may read or write of the memory the GPU writes.
///
/// A frontend whose shaders reach memory the backend does not see (bindless
/// descriptor heaps) can say what they reach. Vertex stages then wait only for
/// the work that wrote it, and run beside everything else. Work without a
/// GpuAccess is ordered by the barriers alone, and counts as able to write
/// anything.

#include <vitreo/types.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace vitreo::graphics {

/// Where the GPU last wrote a resource: the position, in its queue's order, of
/// the last fragment stage and of the last compute or copy work that may have.
/// Resources may share a mark (memory they have in common, or a reused mark):
/// that orders more, never less.
struct GpuWriteMark {
    /// A position holds its queue's number above kQueueShift, so none is 0.
    static constexpr unsigned kQueueShift = 44;

    std::atomic<u64> fragment{0};
    std::atomic<u64> compute{0};
    /// A position of one queue replaced one of another: neither queue can
    /// tell its own last write from this mark any more.
    std::atomic<bool> several_queues{false};

    void wrote_fragment(u64 position) noexcept { note(fragment, position); }
    void wrote_compute(u64 position) noexcept { note(compute, position); }

private:
    void note(std::atomic<u64>& last, u64 position) noexcept {
        u64 before = last.load(std::memory_order_acquire);
        do {
            // Before the position it explains can be seen.
            if (before != 0 && (before >> kQueueShift) != (position >> kQueueShift)) {
                several_queues.store(true, std::memory_order_release);
            }
        } while (!last.compare_exchange_weak(before, position, std::memory_order_acq_rel,
                                             std::memory_order_acquire));
    }
};

/// A mark for a new resource. Marks go round in a ring and are never freed, so
/// recorded work may name one after its resource is gone.
[[nodiscard]] inline GpuWriteMark* next_gpu_write_mark() noexcept {
    static std::array<GpuWriteMark, usize{1} << 16> marks;
    static std::atomic<u32> next{0};
    return &marks[next.fetch_add(1, std::memory_order_relaxed) % marks.size()];
}

/// What one render pass, dispatch or copy reaches of the resources the GPU
/// writes: what vertex stages read (indirect arguments, index and vertex
/// buffers included), what the work writes outside its attachments, and the
/// attachments. One thread at a time adds, and adds what a draw reaches before
/// it records the draw; the thread that encodes may look at the same time.
class GpuAccess {
public:
    GpuAccess() = default;
    GpuAccess(const GpuAccess&) = delete;
    GpuAccess& operator=(const GpuAccess&) = delete;

    void read(GpuWriteMark* mark) { add(m_reads, mark); }
    void write(GpuWriteMark* mark) { add(m_writes, mark); }
    void attach(GpuWriteMark* mark) { add(m_attachments, mark); }
    /// What a vertex stage reads is not known: it waits for every barrier.
    void read_anything() noexcept { m_reads_anything.store(true, std::memory_order_release); }
    /// What the work writes is not known: later vertex stages wait for it.
    void write_anything() noexcept { m_writes_anything.store(true, std::memory_order_release); }

    [[nodiscard]] bool reads_anything() const noexcept {
        return m_reads_anything.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool writes_anything() const noexcept {
        return m_writes_anything.load(std::memory_order_acquire);
    }

    template <class Visit>
    void each_read(Visit&& visit) const {
        std::lock_guard lock(m_mutex);
        for (GpuWriteMark* mark : m_reads) visit(*mark);
    }
    /// Attachments included.
    template <class Visit>
    void each_write(Visit&& visit) const {
        std::lock_guard lock(m_mutex);
        for (GpuWriteMark* mark : m_writes) visit(*mark);
        for (GpuWriteMark* mark : m_attachments) visit(*mark);
    }
    [[nodiscard]] bool attaches(const GpuWriteMark& mark) const {
        std::lock_guard lock(m_mutex);
        return std::binary_search(m_attachments.begin(), m_attachments.end(), &mark, std::less<const GpuWriteMark*>{});
    }

private:
    using Marks = std::vector<GpuWriteMark*>;  ///< sorted, each once
    void add(Marks& marks, GpuWriteMark* mark) {
        // Only the adding thread changes the lists, so it looks without the lock.
        const auto at = std::lower_bound(marks.begin(), marks.end(), mark, std::less<GpuWriteMark*>{});
        if (at != marks.end() && *at == mark) return;
        std::lock_guard lock(m_mutex);
        marks.insert(at, mark);
    }

    mutable std::mutex m_mutex;
    Marks m_reads, m_writes, m_attachments;
    std::atomic<bool> m_reads_anything{false};
    std::atomic<bool> m_writes_anything{false};
};

/// While one lives, the clears, copies and fills its thread records write only
/// what @p access names. For work recorded through calls that take no GpuAccess.
class GpuAccessScope {
public:
    explicit GpuAccessScope(std::shared_ptr<const GpuAccess> access)
        : m_before(std::exchange(slot(), std::move(access))) {}
    ~GpuAccessScope() { slot() = std::move(m_before); }
    GpuAccessScope(const GpuAccessScope&) = delete;
    GpuAccessScope& operator=(const GpuAccessScope&) = delete;

    [[nodiscard]] static const std::shared_ptr<const GpuAccess>& current() noexcept { return slot(); }

private:
    [[nodiscard]] static std::shared_ptr<const GpuAccess>& slot() noexcept {
        thread_local std::shared_ptr<const GpuAccess> access;
        return access;
    }
    std::shared_ptr<const GpuAccess> m_before;
};

}  // namespace vitreo::graphics
