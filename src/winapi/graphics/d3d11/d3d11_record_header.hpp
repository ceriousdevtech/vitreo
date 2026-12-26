// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_record_header.hpp
/// @brief Atomic reference counts shared by every D3D11Manager record.
///
/// COM AddRef/Release/QueryInterface are callable from any thread, and the
/// D3D11.3 functional spec §6.2 makes "destruction of objects ... re-entrant"
/// (C13). The counts are therefore atomics with these transition rules:
///
///  - increments are relaxed (the incrementing thread already holds a
///    reference, so nothing it publishes depends on the increment);
///  - decrements are acq_rel, so the decrement that reaches 0 observes every
///    write any other thread made to the record before its own decrement
///    (the shared_ptr ordering);
///  - a decrement is refused at 0 ("a Release past the application's last
///    reference is its bug; it must not take one the runtime holds"): a CAS
///    loop that never goes below zero;
///  - the thread whose decrement returns 0 is the only one that destroys.
///
/// The records live in std::unordered_map and are copied (a device record is
/// copied before destruction), so the counters are copyable: a copy loads
/// the source once. A copy is never taken concurrently with a transition.
#pragma once

#include <vitreo/common.hpp>

#include <atomic>
#include <optional>

namespace vitreo::winapi::inline d3d11 {

/// A record field written by a child method on any thread and read on others
/// (eviction priority, the offered flag): relaxed atomic, copyable like the
/// counts (a copy loads the source).
template <typename T>
class CopyableAtomic {
public:
    constexpr CopyableAtomic() noexcept = default;
    constexpr CopyableAtomic(T value) noexcept : m_value(value) {}  // NOLINT
    CopyableAtomic(const CopyableAtomic& other) noexcept
        : m_value(other.load()) {}
    CopyableAtomic& operator=(const CopyableAtomic& other) noexcept {
        store(other.load());
        return *this;
    }
    CopyableAtomic& operator=(T value) noexcept {
        store(value);
        return *this;
    }
    operator T() const noexcept { return load(); }  // NOLINT
    [[nodiscard]] T load() const noexcept {
        return m_value.load(std::memory_order_relaxed);
    }
    void store(T value) noexcept {
        m_value.store(value, std::memory_order_relaxed);
    }

private:
    std::atomic<T> m_value{};
};

/// One reference count: an atomic u32 with the transitions above.
class RefCount {
public:
    constexpr RefCount() noexcept = default;
    constexpr explicit RefCount(u32 initial) noexcept : m_count(initial) {}
    RefCount(const RefCount& other) noexcept : m_count(other.load()) {}
    RefCount& operator=(const RefCount& other) noexcept {
        m_count.store(other.load(), std::memory_order_relaxed);
        return *this;
    }

    /// The current count (acquire: a 0 seen here orders after the final
    /// decrement that made it).
    [[nodiscard]] u32 load() const noexcept {
        return m_count.load(std::memory_order_acquire);
    }

    /// Sets the count of a record that is still being built (no other
    /// thread can name it yet, so no transition can race this store).
    void initialize(u32 count) noexcept {
        m_count.store(count, std::memory_order_relaxed);
    }

    /// Adds one reference; returns the new count. A result of 1 is the
    /// 0 -> 1 transition.
    u32 retain() noexcept {
        return m_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    /// Adds one reference unless the count is 0 (a record being destroyed
    /// or already dead): CAS increment-if-nonzero. True if it was taken.
    bool retain_if_nonzero() noexcept {
        u32 count = m_count.load(std::memory_order_relaxed);
        while (count != 0) {
            if (m_count.compare_exchange_weak(count, count + 1,
                                              std::memory_order_acquire,
                                              std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    /// Drops one reference the caller is known to hold; returns the new
    /// count. Use release_if_held when the caller may hold none.
    u32 release() noexcept {
        return m_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    }

    /// Drops one reference unless the count is already 0, which it refuses
    /// (std::nullopt) without changing the count. Returns the new count.
    std::optional<u32> release_if_held() noexcept {
        u32 count = m_count.load(std::memory_order_relaxed);
        while (count != 0) {
            if (m_count.compare_exchange_weak(count, count - 1,
                                              std::memory_order_acq_rel,
                                              std::memory_order_relaxed)) {
                return count - 1;
            }
        }
        return std::nullopt;
    }

private:
    std::atomic<u32> m_count{0};
};

/// A record that only the runtime counts (a swap chain, a deferred context,
/// a D3D10 blob): one internal count.
struct CountedRecord {
    /// Every reference: the application's plus the runtime's.
    RefCount ref_count{1};
};

/// A device child: `ref_count` is every reference (the application's plus
/// the runtime's: bindings, views on a resource), `public_refs` is the
/// application's, which AddRef and Release return. Public 0 -> 1 acquires
/// the parent (device or swap chain), public 1 -> 0 releases it; internal
/// 1 -> 0 destroys the record, once, on the transitioning thread.
struct RecordHeader {
    RefCount ref_count{1};
    /// The references the application holds (see retain_object).
    RefCount public_refs{1};
};

/// A device's two public counts in one word, so that "the immediate context's
/// 0 -> 1 adds a device reference" and "destroy only at {0, 0}" are each one
/// atomic transition:
///   bits  0-30 device count, bits 31-61 context count, bit 63 dying.
class DeviceRefCounts {
public:
    struct Counts {
        u32 device{0};
        u32 context{0};
        bool dying{false};
    };

    constexpr DeviceRefCounts() noexcept = default;
    DeviceRefCounts(const DeviceRefCounts& other) noexcept
        : m_word(other.m_word.load(std::memory_order_acquire)) {}
    DeviceRefCounts& operator=(const DeviceRefCounts& other) noexcept {
        m_word.store(other.m_word.load(std::memory_order_acquire),
                     std::memory_order_relaxed);
        return *this;
    }

    [[nodiscard]] Counts load() const noexcept {
        return unpack(m_word.load(std::memory_order_acquire));
    }
    [[nodiscard]] u32 device() const noexcept { return load().device; }
    [[nodiscard]] u32 context() const noexcept { return load().context; }

    /// Adds a device reference; returns the new device count, or 0 (the
    /// dead-interface answer) once the device is dying.
    u32 retain_device() noexcept {
        u32 result = 0;
        (void)transition(
            [&](Counts& c) {
                if (c.dying) return false;
                result = ++c.device;
                return true;
            },
            std::memory_order_relaxed);
        return result;
    }

    /// Adds an immediate-context reference; the context's 0 -> 1 adds a
    /// device reference in the same transition. Returns the new context
    /// count, or 0 once the device is dying.
    u32 retain_context() noexcept {
        u32 result = 0;
        (void)transition(
            [&](Counts& c) {
                if (c.dying) return false;
                if (c.context++ == 0) ++c.device;
                result = c.context;
                return true;
            },
            std::memory_order_relaxed);
        return result;
    }

    /// Drops a device reference unless the count is 0 (refused: nullopt).
    std::optional<u32> release_device() noexcept {
        u32 result = 0;
        if (!transition(
                [&](Counts& c) {
                    if (c.device == 0) return false;
                    result = --c.device;
                    return true;
                },
                std::memory_order_acq_rel)) {
            return std::nullopt;
        }
        return result;
    }

    /// Drops an immediate-context reference unless the count is 0 (refused:
    /// nullopt); the context's 1 -> 0 drops the device reference it added,
    /// in the same transition. Returns the new context count.
    std::optional<u32> release_context() noexcept {
        u32 result = 0;
        if (!transition(
                [&](Counts& c) {
                    if (c.context == 0) return false;
                    result = --c.context;
                    if (result == 0 && c.device != 0) --c.device;
                    return true;
                },
                std::memory_order_acq_rel)) {
            return std::nullopt;
        }
        return result;
    }

    /// Drops every reference (a creation that failed to hand its outputs
    /// to the caller): the device is then at {0, 0}.
    void clear() noexcept {
        (void)transition(
            [](Counts& c) {
                c.device = 0;
                c.context = 0;
                return true;
            },
            std::memory_order_acq_rel);
    }

    /// The one-shot destruction claim: succeeds only from {0, 0, !dying}.
    /// Exactly one caller ever gets true.
    bool try_mark_dying() noexcept {
        u64 expected = 0;
        return m_word.compare_exchange_strong(expected, kDyingBit,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire);
    }

private:
    static constexpr u64 kCountMask = (u64{1} << 31) - 1;
    static constexpr unsigned kContextShift = 31;
    static constexpr u64 kDyingBit = u64{1} << 63;

    static Counts unpack(u64 word) noexcept {
        return Counts{static_cast<u32>(word & kCountMask),
                      static_cast<u32>((word >> kContextShift) & kCountMask),
                      (word & kDyingBit) != 0};
    }
    static u64 pack(const Counts& c) noexcept {
        return (u64{c.device} & kCountMask) |
               ((u64{c.context} & kCountMask) << kContextShift) |
               (c.dying ? kDyingBit : 0);
    }

    template <typename F>
    bool transition(F&& change, std::memory_order success) noexcept {
        u64 word = m_word.load(std::memory_order_relaxed);
        for (;;) {
            Counts counts = unpack(word);
            if (!change(counts)) return false;
            if (m_word.compare_exchange_weak(word, pack(counts), success,
                                             std::memory_order_relaxed)) {
                return true;
            }
        }
    }

    std::atomic<u64> m_word{0};
};

} // namespace vitreo::winapi::d3d11
