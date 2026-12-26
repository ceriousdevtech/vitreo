// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file rotate_lowering_override.hpp
/// @brief Whether the JIT lowers ROL/ROR m, imm8 with a count above one.
///
/// Those forms write OF by the by-CL rule (rotate_flags.hpp). The stencil,
/// long-mode and IR lowerings model it. Tests can force the native lowerings
/// to run them against the interpreter.
///
/// The override is not part of the compile-memo key or the translation-store
/// key, so it is only valid in a process that uses neither (the test
/// binaries), and it must not change while a compile is in flight.

#include "core/cpu/rotate_flags.hpp"

namespace vitreo::cpu::jit {

void set_native_memory_rotate_imm_for_test(bool native) noexcept;
[[nodiscard]] bool native_memory_rotate_imm_for_test() noexcept;

/// True when the JIT must delegate @p instr to the interpreter.
[[nodiscard]] inline bool rotate_memory_immediate_delegated(
    const DecodedInstruction& instr) noexcept {
    return rotate_memory_immediate_writes_of(instr) &&
           !native_memory_rotate_imm_for_test();
}

}  // namespace vitreo::cpu::jit
