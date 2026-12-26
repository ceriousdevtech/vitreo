// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file stack_window_jit.hpp
/// @brief The translated-code half of the stack window
///        (core/memory/stack_window.hpp): stopping a thread that runs on a
///        window that is being revoked, and refreshing a window whose entry
///        test failed.

#include "core/memory/stack_window.hpp"

#include <vitreo/types.hpp>

#include <signal.h>

namespace vitreo::cpu::jit {

struct JitContext;

/// Give @p ctx's window its shootdown and refresh entry points.
void init_stack_window(JitContext& ctx) noexcept;

/// Tests: whether contexts made from now on may have a window. Without one
/// (the state of a process whose signal stub could not be located) blocks use
/// the leased entry proof.
void set_stack_window_available_for_test(bool available) noexcept;

/// What a fault on the window's account wants done with the thread.
enum class StackWindowFault : u8 {
    NotOurs,      ///< an ordinary fault
    Resume,       ///< handled: return from the signal
    LeaveBlock,   ///< revoked: exit at the faulting guest instruction
    Interpret,    ///< a misaligned window access: exit and interpret it
};

/// Classify a data fault at @p pc in translated code. Async-signal-safe.
[[nodiscard]] StackWindowFault classify_stack_window_fault(
    ucontext_t* uc, uintptr_t pc, bool alignment) noexcept;

/// The word translated code reads its own just-pushed return address with
/// (JitCompiler::emit_shadow_tab_push, emit_native_call_landing_pad):
/// LDR X4, [X14, Xrsp]. It follows the guest instruction it belongs to, so a
/// revoked thread cannot leave the block there.
[[nodiscard]] constexpr u32 shadow_return_load_word(u8 rsp_arm) noexcept {
    return 0xF8606800u | (u32{rsp_arm} << 16) | (14u << 5) | 4u;
}

}  // namespace vitreo::cpu::jit
