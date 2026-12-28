// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

#include <vitreo/types.hpp>

#include <vector>

namespace vitreo::cpu::jit {

/// kLinearCheckMixedRead in either of two check bytes, as an AND immediate.
inline constexpr u32 kFieldReadMask = 0x08080808u;

/// One block's field accesses, `[base + disp]` (jit_memory_emit_field.cpp).
struct FieldAccessPlan {
    /// The register that holds a base's page index, and the one that holds its
    /// host address plus a displacement.
    static constexpr u8 kIndex = 3;
    static constexpr u8 kHost = 17;
    /// The register the check bytes are read into.
    static constexpr u8 kCheck = 8;

    /// The cold side of one access: all of it again, in the ordinary form.
    /// Plain data, so that a template of a lowering can carry it
    /// (ir/ir_arm_template.inc).
    struct Arm {
        usize branch_pos{0};
        usize return_pos{0};
        u32 owner{~0u};
        i32 disp{0};
        /// X17 - (linear base + base) once the access is done.
        i32 host_disp{0};
        u16 xmm_live{0};
        /// XMM registers its stub stores before anything else.
        u16 xmm_flush{0};
        u8 value{0xFF};
        u8 base{0xFF};
        /// Where the arm puts base + disp.
        u8 address{0xFF};
        u8 width{0};
        u8 nzcv_kind{0xFF};
        bool store{false};
        bool bit_test{false};
        bool spill_nzcv{false};
        bool restore_nzcv{false};
        /// A later access relies on X3 / X17 as this one left them.
        bool restore_index{false};
        bool restore_host{false};
    };
    std::vector<Arm> arms;

    /// X3 = `base` >> 14 and X17 = linear base + `base` + `host_disp`, as of
    /// code position `pos`. Set up on the one path that leads here.
    struct Shared {
        bool valid{false};
        u8 base{0xFF};
        i32 host_disp{0};
        usize pos{0};
        /// The first arm that skips the word which set each of them up.
        usize index_arm{0};
        usize host_arm{0};
    };
    Shared shared;

    /// `address` = `base` + `disp` as of code position `pos`: an address word
    /// that has another reader still to come.
    struct Note {
        bool valid{false};
        u8 address{0xFF};
        u8 base{0xFF};
        i32 disp{0};
        usize pos{0};
    };
    Note note;

    /// For a 32-bit guest's view (jit_memory_emit_direct32.cpp): as of code
    /// position `pos` X@p reg is the host address, in the view, of W@p base +
    /// `offset`, or of the guest address `offset`.
    struct ViewNote {
        bool valid{false};
        bool constant{false};
        u8 reg{0xFF};
        u8 base{0xFF};
        u32 offset{0};
        usize pos{0};
        u32 used{0};
    };
    /// The registers they are in, one each.
    static constexpr u8 kViewNote = 6;
    ViewNote view[2];
    u32 view_clock{0};
    [[nodiscard]] u8 view_register(const ViewNote& at) const noexcept {
        return static_cast<u8>(kViewNote + (&at - view));
    }

    /// Said by each tier of the access it is about to emit. Its lowering is a
    /// straight line around the access:
    bool straight{false};
    /// The access is the only reader of its address register.
    bool only_use{false};
    /// Another access through the same base is likely to follow.
    bool more{false};

    void forget() noexcept {
        shared = {};
        note = {};
        for (ViewNote& at : view) at = {};
    }
    void begin_block() noexcept {
        arms.clear();
        forget();
        straight = only_use = more = false;
    }
};

}  // namespace vitreo::cpu::jit
