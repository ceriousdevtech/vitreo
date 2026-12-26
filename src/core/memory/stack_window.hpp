// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file stack_window.hpp
/// @brief A thread's stack window: the guest pages around its RSP that
///        translated code may read and write without a per-access check.
///
/// WHY ACCESSES ARE CHECKED AT ALL. The host's pages are 16 KiB and the
/// guest's 4 KiB. Where the four guest pages of a host page agree, the
/// hardware enforces the guest's protection by itself; where they do not, or
/// where a store owes somebody a notification (translated code, a write
/// watch), the check byte of the host page sends the access to a helper
/// (kLinearCheckMixedProt and friends). A stack page is none of these in
/// practice, but translated code has to ask, on every PUSH, POP, CALL, RET
/// and spill.
///
/// WHAT A WINDOW SAYS. While a window [lo, hi) is published, every guest page
/// in it is committed, readable and writable, holds no translated code and is
/// not write-watched. So any access inside it has one correct outcome: the
/// plain host access. A block tests once, at its entry, that RSP is far enough
/// inside the window for every stack access it makes, and then makes them
/// unchecked.
///
/// WHAT KEEPS IT TRUE. Not a lease held by the reader: whoever is about to
/// make a page in a window anything less than that revokes the window FIRST.
/// Revoking is what a TLB shootdown is on the processor the guest thinks it
/// has: after it returns, no other thread completes another access on the old
/// permission.
///
///  1. The window is emptied, so the next block entry test fails.
///  2. The window's copy of the linear base gets kPoison, a bit that moves
///     every address formed from it out of the address space. Translated code
///     reloads its base register from this copy after every call out, so a
///     thread that is inside a helper comes back to a base that faults.
///  3. A thread that is executing translated code has the base in a register.
///     It is stopped, given the poison in that register, and let go
///     (shoot_down). Its next guest access faults, and the fault handler
///     leaves the block at that instruction with the exact guest state.
///
/// The thread that owns the window needs step 2 only: it is in a helper.
///
/// Locking. A window is changed under its own lock, by its thread (refresh)
/// or by a revoker; the list of windows has a mutex of its own, taken before
/// any window's lock. Region protection is read under
/// GuestMemory::m_regions_mutex (shared) and changed under it (exclusive),
/// and every change revokes inside that critical section, so a window can
/// never be computed from a state that is already on its way out. The
/// code-page and write-watch publishers hold no such lock: they set their
/// check-byte bit, then revoke, while a refresh publishes its range, then
/// reads the bits. One of the two sees the other (both sides are sequentially
/// consistent), so either the refresh leaves the page out or the revoker
/// finds the range.

#include <vitreo/types.hpp>

#include <os/lock.h>
#include <pthread.h>

namespace vitreo {

/// Laid out for translated code (JitContext holds one at a fixed offset): the
/// entry test is `LDP guard_lo, bound; SUB; SUB; ORR; TBNZ #63`.
///
/// Plain integers accessed through the __atomic builtins, so the struct stays
/// standard-layout for the emitters' offsetof.
struct StackWindow {
    /// The base with this bit set is no host address: it is above the 47-bit
    /// user address space, below the top byte that address translation
    /// ignores, and one bit can be recognised and removed exactly.
    static constexpr u8 kPoisonBit = 50;
    static constexpr u64 kPoison = u64{1} << kPoisonBit;
    /// Bytes below and above RSP the short entry test guarantees. An access
    /// outside them is not made through the window; a thread this close to an
    /// end of its window compares against [lo, hi) itself. Most blocks reach
    /// no more than kNear above RSP, and a thread's outer loops run just below
    /// the top of its stack: those test against the nearer bound.
    static constexpr u64 kBelow = 1024;
    static constexpr u64 kNear = 256;
    static constexpr u64 kAbove = 2048;
    /// An empty window: bound - guard_lo is 2^64 - 1, and two differences
    /// that are both below 2^63 cannot add up to that, so no RSP passes.
    static constexpr u64 kEmptyLo = 1;
    static constexpr u64 kEmptyHi = 0;

    /// RSP passes the short test when guard_lo <= RSP <= the block's bound.
    /// guard_lo lies between the two bounds, so either pair is one LDP.
    u64 guard_far{kEmptyHi};
    u64 guard_lo{kEmptyLo};
    u64 guard_near{kEmptyHi};
    u64 lo{kEmptyLo};
    u64 hi{kEmptyHi};
    /// The linear base translated x64 code runs on, with kPoison from a
    /// revocation until the thread next enters a block chain or refreshes.
    u64 base{0};
    /// Bumped whenever the bounds stop vouching for what was proved against
    /// them, by a revocation or by a refresh that replaced them: a chain that
    /// was suspended under a nested one learns from it that its proof is gone.
    u64 revocations{0};
    /// The code a block calls when its entry test fails (all registers kept).
    void* refresh_stub{nullptr};
    /// Stops the thread and poisons its registers. Null: windows are off.
    void (*shoot_down)(StackWindow& window) noexcept {nullptr};
    /// The GuestMemory it describes, as an identity only.
    const void* memory{nullptr};
    /// The thread that runs on this window, its Mach port, and the end of its
    /// native stack (a shootdown walks its frames).
    pthread_t owner{nullptr};
    u64 stack_top{0};
    /// Ranges this thread ran on lately. A program that switches between
    /// stacks (fibers) gets each one back without walking the region table.
    struct Range {
        u64 lo{kEmptyLo};
        u64 hi{kEmptyHi};
    };
    static constexpr u32 kSpares = 8;
    /// What translated code never reads.
    struct Side {
        Range spares[kSpares];
        /// The range being taken away, for shoot_down.
        Range revoked;
        /// The thread's alternate signal stack, [lo, hi). Running there means
        /// a handler.
        u64 signal_lo{0};
        u64 signal_hi{0};
    };
    Side* side{nullptr};
    u32 next_spare{0};
    u32 port{0};
    os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    u32 registered{0};
    u64 reserved{0};
};
static_assert(sizeof(StackWindow) == 128);

namespace stack_window {

/// Make @p window the calling thread's: drops what another thread proved.
void adopt(StackWindow& window) noexcept;

/// Enter @p window in the list revokers walk. Before anything is published.
void add(StackWindow& window, const void* memory) noexcept;

/// Bring back a spare range that holds [need_lo, need_hi).
bool reuse(StackWindow& window, u64 base, u64 need_lo, u64 need_hi) noexcept;

/// Publish the part of [lo, hi) around @p rsp that @p usable leaves. It runs
/// after the range is visible to revokers, and returns false when nothing is
/// left.
bool publish(StackWindow& window, u64 base, u64 rsp, u64 lo, u64 hi,
             bool (*usable)(const void* memory, u64 rsp, u64& lo, u64& hi)) noexcept;

/// Revoke every window of @p memory that overlaps [lo, hi). On return no
/// thread completes another unchecked access there.
void revoke(const void* memory, u64 lo, u64 hi) noexcept;

/// Forget @p window (its thread is going away).
void remove(StackWindow& window) noexcept;

/// Windows revoked so far, for the tests.
[[nodiscard]] u64 revocation_count() noexcept;

}  // namespace stack_window

}  // namespace vitreo
