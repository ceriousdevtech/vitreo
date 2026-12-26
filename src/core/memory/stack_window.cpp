// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file stack_window.cpp
/// @brief The registry of stack windows and their revocation.

#include "stack_window.hpp"

#include <atomic>
#include <mutex>
#include <vector>

#include <mach/mach.h>
#include <signal.h>

namespace vitreo::stack_window {

namespace {

struct Registry {
    std::mutex mutex;
    std::vector<StackWindow*> windows;
    std::atomic<u32> count{0};
    std::atomic<u64> revocations{0};
};

/// Never destroyed: a thread may outlive static destruction and still leave.
Registry& registry() noexcept {
    static Registry* const r = new Registry;
    return *r;
}

struct WindowLock {
    explicit WindowLock(StackWindow& w) noexcept : window(w) {
        os_unfair_lock_lock(&window.lock);
    }
    ~WindowLock() { os_unfair_lock_unlock(&window.lock); }
    WindowLock(const WindowLock&) = delete;
    WindowLock& operator=(const WindowLock&) = delete;
    StackWindow& window;
};

u64 load(const u64& field) noexcept {
    return __atomic_load_n(&field, __ATOMIC_SEQ_CST);
}
void store(u64& field, u64 value) noexcept {
    __atomic_store_n(&field, value, __ATOMIC_SEQ_CST);
}

/// The guard's pair first: a thread that reads a mix of old and new bounds is
/// stopped by the shootdown that follows.
void empty(StackWindow& w) noexcept {
    store(w.guard_near, StackWindow::kEmptyHi);
    store(w.guard_far, StackWindow::kEmptyHi);
    store(w.guard_lo, StackWindow::kEmptyLo);
    store(w.lo, StackWindow::kEmptyLo);
    store(w.hi, StackWindow::kEmptyHi);
}

[[nodiscard]] bool overlaps(const u64& lo, const u64& hi, u64 from, u64 to) noexcept {
    const u64 l = load(lo);
    const u64 h = load(hi);
    return l < h && l < to && h > from;
}

[[nodiscard]] bool overlaps(const StackWindow& w, u64 from, u64 to) noexcept {
    if (overlaps(w.lo, w.hi, from, to)) return true;
    for (u32 i = 0; i < StackWindow::kSpares; ++i) {
        if (overlaps(w.side->spares[i].lo, w.side->spares[i].hi, from, to)) return true;
    }
    return false;
}

/// What a chain suspended under the calling one proved is no longer vouched
/// for by the bounds: nobody will revoke those any more, so it has to see
/// that they went. The calling chain itself is at a block entry, with nothing
/// proved in use, so the poison an earlier revocation left goes.
void restart(StackWindow& w, u64 base) noexcept {
    store(w.base, base);
    (void)__atomic_fetch_add(&w.revocations, u64{1}, __ATOMIC_SEQ_CST);
}

void open_guard(StackWindow& w, u64 lo, u64 hi) noexcept {
    if (hi - lo <= StackWindow::kBelow + StackWindow::kAbove) return;
    store(w.guard_lo, lo + StackWindow::kBelow);
    store(w.guard_near, hi - StackWindow::kNear);
    store(w.guard_far, hi - StackWindow::kAbove);
}

/// Move the current range to a spare slot.
void retire(StackWindow& w) noexcept {
    const u64 lo = w.lo;
    const u64 hi = w.hi;
    empty(w);
    if (lo >= hi) return;
    StackWindow::Range* slot = nullptr;
    for (u32 i = 0; i < StackWindow::kSpares && slot == nullptr; ++i) {
        StackWindow::Range& r = w.side->spares[i];
        // A range that grew or shrank replaces its former self.
        if (r.lo < hi && lo < r.hi) slot = &r;
    }
    if (slot == nullptr) slot = &w.side->spares[w.next_spare++ % StackWindow::kSpares];
    store(slot->hi, StackWindow::kEmptyHi);
    store(slot->lo, lo);
    store(slot->hi, hi);
}

/// The calling thread's alternate signal stack.
void note_signal_stack(StackWindow& w) noexcept {
    if (w.side == nullptr) return;
    stack_t signals{};
    const bool own = sigaltstack(nullptr, &signals) == 0 &&
                     (signals.ss_flags & SS_DISABLE) == 0;
    w.side->signal_lo = own ? reinterpret_cast<u64>(signals.ss_sp) : 0;
    w.side->signal_hi = own ? w.side->signal_lo + signals.ss_size : 0;
}

}  // namespace

void adopt(StackWindow& window) noexcept {
    WindowLock lock(window);
    empty(window);
    if (window.side != nullptr) {
        for (u32 i = 0; i < StackWindow::kSpares; ++i) {
            store(window.side->spares[i].hi, StackWindow::kEmptyHi);
        }
    }
    window.owner = pthread_self();
    window.port = static_cast<u32>(pthread_mach_thread_np(window.owner));
    window.stack_top = reinterpret_cast<u64>(pthread_get_stackaddr_np(window.owner));
    note_signal_stack(window);
}

void add(StackWindow& window, const void* memory) noexcept {
    if (window.registered != 0) return;
    if (window.side == nullptr) {
        window.side = new StackWindow::Side;
        note_signal_stack(window);
    }
    window.memory = memory;
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    r.windows.push_back(&window);
    window.registered = 1;
    r.count.fetch_add(1, std::memory_order_seq_cst);
}

bool reuse(StackWindow& window, u64 base, u64 need_lo, u64 need_hi) noexcept {
    if (window.registered == 0 || need_lo >= need_hi) return false;
    WindowLock lock(window);
    // Revoked, or left on another stack: a range that is still listed here has
    // not been revoked, whoever asks.
    for (u32 i = 0; i < StackWindow::kSpares; ++i) {
        StackWindow::Range& r = window.side->spares[i];
        const u64 lo = r.lo;
        const u64 hi = r.hi;
        if (lo >= hi || need_lo < lo || need_hi > hi) continue;
        store(r.hi, StackWindow::kEmptyHi);
        retire(window);
        restart(window, base);
        store(window.lo, lo);
        store(window.hi, hi);
        open_guard(window, lo, hi);
        return true;
    }
    return false;
}

bool publish(StackWindow& window, u64 base, u64 rsp, u64 lo, u64 hi,
             bool (*usable)(const void*, u64, u64&, u64&)) noexcept {
    WindowLock lock(window);
    retire(window);
    restart(window, base);
    if (hi <= lo || rsp < lo || rsp > hi) return false;
    // Visible to a revoker before the check bytes are read; translated code
    // reads only the guard's pair until this returns.
    store(window.lo, lo);
    store(window.hi, hi);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!usable(window.memory, rsp, lo, hi)) {
        empty(window);
        return false;
    }
    store(window.lo, lo);
    store(window.hi, hi);
    open_guard(window, lo, hi);
    return true;
}

void revoke(const void* memory, u64 lo, u64 hi) noexcept {
    Registry& r = registry();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (r.count.load(std::memory_order_seq_cst) == 0 || hi <= lo) return;
    const pthread_t self = pthread_self();
    std::lock_guard<std::mutex> list(r.mutex);
    for (StackWindow* const w : r.windows) {
        if (w->memory != memory) continue;
        // Before looking: its thread may be moving a range between the spares
        // and the window, and has it in neither for a moment.
        WindowLock lock(*w);
        if (!overlaps(*w, lo, hi)) continue;
        for (u32 i = 0; i < StackWindow::kSpares; ++i) {
            StackWindow::Range& spare = w->side->spares[i];
            if (overlaps(spare.lo, spare.hi, lo, hi)) {
                store(spare.hi, StackWindow::kEmptyHi);
            }
        }
        // A chain suspended under the thread's current one may stand on any
        // range that left: `retire` counted that for it already.
        if (!overlaps(w->lo, w->hi, lo, hi)) continue;
        w->side->revoked = {w->lo, w->hi};
        empty(*w);
        (void)__atomic_fetch_or(&w->base, StackWindow::kPoison, __ATOMIC_SEQ_CST);
        (void)__atomic_fetch_add(&w->revocations, u64{1}, __ATOMIC_SEQ_CST);
        r.revocations.fetch_add(1, std::memory_order_relaxed);
        if (w->owner != self && w->shoot_down != nullptr) w->shoot_down(*w);
    }
}

void remove(StackWindow& window) noexcept {
    if (window.registered != 0) {
        Registry& r = registry();
        std::lock_guard<std::mutex> list(r.mutex);
        std::erase(r.windows, &window);
        window.registered = 0;
        r.count.fetch_sub(1, std::memory_order_seq_cst);
    }
    delete window.side;
    window.side = nullptr;
}

u64 revocation_count() noexcept {
    return registry().revocations.load(std::memory_order_relaxed);
}

}  // namespace vitreo::stack_window
