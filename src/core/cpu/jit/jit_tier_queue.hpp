// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file jit_tier_queue.hpp
/// @brief Tier-1 compiles that guest threads leave to helper threads.
///
/// An optimizing compile takes hundreds of microseconds, some a few
/// milliseconds, and a thread that meets new code asks for several in a row.
/// Without helpers the guest thread would stand still for all of them. The
/// block runs correctly at tier 0 meanwhile, so its thread goes on with that,
/// and a helper thread of a lower class (runtime/execution/tier1_helpers.hpp)
/// compiles tier 1 into the process-wide memo. The counter of every tier-0
/// translation that asked then goes to zero: its next entry asks once more,
/// finds the identity hot and adopts the finished code.
///
/// A guest thread never waits for a helper. On a full machine a helper may
/// get no core: once a request is kPatienceUs old, the thread that asks again
/// raises the helpers, and after kTakeOverUs it compiles what none has begun.
///
/// Only what a guest thread was about to compile anyway is ever queued. With
/// no helpers, a full queue, or a process behind a game, the guest thread
/// compiles.

#include <vitreo/common.hpp>

#include <pthread.h>

namespace vitreo {
class GuestMemory;
}

namespace vitreo::cpu::jit {

struct QueuedTier1 {
    GuestAddr start{0};
    u64 code_hash{0};  ///< of the bytes the tier-0 translation was made from
    u64 hot_mask{0};   ///< cold pieces its run so far entered often
    bool is_64bit{false};
};

class Tier1Queue {
public:
    /// Requests waiting for a helper. More than this is a burst (a program
    /// loading) that the asking threads get through sooner themselves.
    static constexpr usize kMaxWaiting = 256;
    /// Entries at tier 0 before a waiting block's thread asks again.
    static constexpr u32 kWaitEntries = 2048;
    static constexpr u32 kPatienceUs = 500;
    static constexpr u32 kTakeOverUs = 4000;
    /// Threads that may call take().
    static constexpr usize kMaxHelpers = 4;

    enum class Answer : u8 {
        Compile,  ///< the caller compiles it itself
        Wait,     ///< a helper has it or will; stay at tier 0
    };
    /// @p slot: the tier slot whose counter asked.
    [[nodiscard]] static Answer ask(const GuestMemory& memory, const QueuedTier1& job,
                                    u32 slot);

    /// A helper has this identity or will.
    [[nodiscard]] static bool pending(const GuestMemory& memory, GuestAddr start,
                                      u64 code_hash) noexcept;

    /// Accept requests from compilers of @p memory.
    static void open(const GuestMemory& memory) noexcept;
    /// Refuse requests, drop those waiting and send every helper home, raised:
    /// the process is about to wait for them.
    static void close() noexcept;
    /// @p helper will call take(). Known from its creation on: on a full
    /// machine it must be possible to raise one that has not run yet.
    static void enlist(pthread_t helper) noexcept;
    /// Helper: the oldest request, waiting for one. False once closed.
    [[nodiscard]] static bool take(QueuedTier1& out) noexcept;
    /// Helper: @p job is over. @p ready: its identity is hot, so the
    /// translations that asked are told; otherwise they ask again later.
    static void finished(const QueuedTier1& job, bool ready) noexcept;

    /// Raises a helper for the part of a compile that takes shared locks: if
    /// it lost its core inside one, it would hold up guest threads.
    class Urgent {
    public:
        explicit Urgent(bool helper) noexcept;
        ~Urgent();
        Urgent(const Urgent&) = delete;
        Urgent& operator=(const Urgent&) = delete;

    private:
        const bool m_raised;
    };

    struct Stats {
        u64 queued{0};      ///< requests left to a helper
        u64 ready{0};       ///< of those, finished by one
        u64 retried{0};     ///< of those, not possible at that moment
        u64 taken_back{0};  ///< compiled by the guest thread after waiting
        u64 raised{0};      ///< times old requests raised the helpers
        u64 refused{0};     ///< queue full or process behind a game
    };
    [[nodiscard]] static Stats stats() noexcept;
};

}  // namespace vitreo::cpu::jit
