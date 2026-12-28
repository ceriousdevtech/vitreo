// SPDX-License-Identifier: LGPL-2.1-only

/// @file x87_moves.hpp
/// @brief The x87 forms that need no host floating-point environment.
///
/// Loads, stores, register moves and FNSTCW change the format of a value or its
/// place. Their translations are integer code, and their soft-float helpers
/// take RC from the control word. So a run of SSE arithmetic around them (the
/// 32-bit ABIs return every float in ST(0)) keeps the SSE environment installed.

#pragma once

#include "core/cpu/decode/opcodes.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/math/host_fenv.hpp"

namespace vitreo::cpu {

/// True when neither the result nor any status flag of @p op depends on the
/// host's FPCR/FPSR, as long as its C++ helper runs in X87MoveEnvironment.
[[nodiscard]] constexpr bool is_x87_move(Opcode op) noexcept {
    switch (op) {
    case Opcode::FLD_M32: case Opcode::FLD_M64: case Opcode::FLD_STI:
    case Opcode::FLD1: case Opcode::FLDZ:
    case Opcode::FILD_M16: case Opcode::FILD_M32: case Opcode::FILD_M64:
    case Opcode::FST_M32: case Opcode::FSTP_M32:
    case Opcode::FST_M64: case Opcode::FSTP_M64:
    case Opcode::FST_STI: case Opcode::FSTP_STI: case Opcode::FXCH_STI:
    case Opcode::FIST_M16: case Opcode::FIST_M32:
    case Opcode::FISTP_M16: case Opcode::FISTP_M32: case Opcode::FISTP_M64:
    case Opcode::FISTTP_M16: case Opcode::FISTTP_M32: case Opcode::FISTTP_M64:
    case Opcode::FNSTCW_M16:
        return true;
    default:
        return false;
    }
}

/// Runs the C++ side of an x87 move in the x87 environment, whose conversions
/// neither flush denormals nor charge SSE with a flag, and gives an SSE
/// environment that was installed back afterwards: translated code around the
/// move counts on it.
class X87MoveEnvironment {
public:
    explicit X87MoveEnvironment(const CpuState& cpu) noexcept
        : m_cpu(cpu),
          m_sse(*math::installed_sse_environment_key() <= 0xFFFFFFFFull) {
        math::apply_x87_rounding(cpu.fpu.control_word);
    }
    ~X87MoveEnvironment() {
        if (m_sse) math::apply_sse_rounding(m_cpu.sse.mxcsr);
    }
    X87MoveEnvironment(const X87MoveEnvironment&) = delete;
    X87MoveEnvironment& operator=(const X87MoveEnvironment&) = delete;

private:
    const CpuState& m_cpu;
    const bool m_sse;
};

} // namespace vitreo::cpu
