// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

#include <vitreo/types.hpp>

#include <limits>
#include <vector>

namespace vitreo::cpu::jit {

/// Whether @p w may write general register @p reg. False only where that is
/// certain from the encoding class (Arm ARM C4.1); a branch is "yes", because
/// what lies between it and its target is not on every path.
[[nodiscard]] inline bool word_may_write(u32 w, u8 reg) noexcept {
    if (w == 0) return true;  // a branch not placed yet
    // NOP: a dead vector store the finished block no longer makes
    // (xmm_dse_resolve). It has to read the same before and after.
    if (w == 0xD503201Fu) return false;
    if ((w & 0x1C000000u) == 0x14000000u) {
        const bool barrier = (w & 0xFFFFF01Fu) == 0xD503301Fu;  // DMB / DSB / ISB
        return !barrier;
    }
    const auto field = [&](u32 lsb) { return ((w >> lsb) & 31u) == reg; };
    if ((w & 0x0A000000u) != 0x08000000u) return field(0);
    const bool vector = ((w >> 26) & 1u) != 0;
    const u32 kind = (w >> 27) & 7u;
    if (kind == 1) {  // exclusive, ordered, CAS / CASP; vector structures
        const u32 rs = (w >> 16) & 31u;
        return field(0) || field(10) || rs == reg || rs + 1 == reg || (w & 31u) + 1 == reg ||
               (vector && field(5));
    }
    if (kind == 5) {                                           // pair
        const bool writeback = ((w >> 23) & 1u) != 0;
        return (!vector && (field(0) || field(10))) || (writeback && field(5));
    }
    if (kind == 7) {
        const bool writeback = ((w >> 24) & 1u) == 0 && ((w >> 21) & 1u) == 0 &&
                               ((w >> 10) & 1u) != 0;
        return (!vector && field(0)) || (writeback && field(5));
    }
    // Literal loads and LDAPUR / STLUR.
    return !vector && field(0);
}

/// Whether @p w ends the life of an anchor in X17: it may write X17, or it is
/// a guest access of its own, which a fault can replace with a branch to code
/// that may use X17 (linear_fault_patch.cpp). A window access is neither, and
/// nor is one to CpuState, JitContext or the host stack.
///
/// The emitter asks this of the words it has just emitted and the revoker of
/// the words a stopped thread is about to run. One rule for both, or a live
/// anchor would miss its poison.
[[nodiscard]] inline bool word_ends_anchor(u32 w) noexcept {
    if (word_may_write(w, 17)) return true;
    if ((w & 0x0A000000u) != 0x08000000u) return false;
    const u32 base = (w >> 5) & 31u;
    return base != 17 && base != 19 && base != 20 && base != 31;
}

/// One block's use of the stack window (jit_memory_emit_stack_window.cpp).
/// Every offset is in bytes from RSP at the block's entry.
struct StackWindowPlan {
    /// The register an Anchor lives in.
    static constexpr u8 kAnchor = 17;
    /// Length of the entry test (JitCompiler::emit_stack_window_guard).
    static constexpr u32 kGuardWords = 5;
    static constexpr i32 kUnknown = std::numeric_limits<i32>::min() + 1;

    /// A register that holds entry RSP + `offset` as of code position `pos`.
    struct Note {
        bool valid{false};
        u8 reg{0xFF};
        /// The access about to be emitted is the only reader of `reg`.
        bool only_use{false};
        i32 offset{0};
        usize pos{0};
    };
    /// X17 = linear base + entry RSP + `offset` as of code position `pos`.
    struct Anchor {
        bool valid{false};
        i32 offset{0};
        usize pos{0};
    };

    bool active{false};
    /// The entry test of an earlier part of the trace vouches for this one.
    /// Every offset below is from RSP at that test.
    bool shared{false};
    /// A native loop back to the block's start would run on a moved RSP, so
    /// it goes through the entry test instead.
    bool loop_moves_rsp{false};
    /// The interval [lo, hi) the entry test proves.
    i32 lo{0};
    i32 hi{0};
    /// RSP before each instruction, or kUnknown.
    std::vector<i32> rsp;
    /// Index of the segment being emitted (a mixed-tier trace has several).
    u32 first{0};

    // The instruction being lowered.
    i32 current{kUnknown};
    bool straight{false};
    bool single{false};
    Note pin;
    Note ea;
    Anchor anchor;
    /// An alignment check that every path to here has passed: entry RSP +
    /// `offset` is a multiple of 16.
    struct Aligned {
        bool valid{false};
        i32 offset{0};
    };
    Aligned aligned;

    /// Where paths meet: nothing that was set up on one of them holds.
    void forget_path() noexcept {
        anchor = {};
        aligned = {};
    }

    /// At a boundary between segments no register is known to hold anything.
    void forget_registers() noexcept {
        current = kUnknown;
        pin = {};
        ea = {};
        forget_path();
    }
    /// RSP before instruction @p index of the segment being emitted.
    [[nodiscard]] i32 rsp_before(u32 index) const noexcept {
        const usize at = usize{first} + index;
        return at < rsp.size() ? rsp[at] : kUnknown;
    }
    [[nodiscard]] bool ea_is(u8 reg) const noexcept { return ea.valid && ea.reg == reg; }
};

}  // namespace vitreo::cpu::jit
