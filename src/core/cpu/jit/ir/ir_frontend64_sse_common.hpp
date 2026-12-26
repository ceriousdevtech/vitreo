// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_frontend64_sse_common.hpp
/// @brief Operand and prefix rules the long-mode SSE families share.

#pragma once

#include "ir_frontend_internal.hpp"

namespace vitreo::cpu::jit::ir {

inline constexpr u8 kElemB = 0, kElemH = 1, kElemS = 2, kElemD = 3;  // Inst::vec_elem

/// The second operand of an `xmm, xmm/m` form.
enum class SseSrc : u8 {
    M128,   ///< all of XMM, or a 16-byte aligned m128
    M32,    ///< the low dword: a scalar form, or an m32 with no alignment rule
    M64,    ///< the low qword: a scalar form, or an m64 with no alignment rule
};

/// The mandatory prefix the decoder folded into the opcode. The other of
/// F3/F2 is then meaningless and declined, as is either on an NP/66 opcode.
enum class SsePfx : u8 { None, F3, F2 };

[[nodiscard]] inline bool sse_prefixes_ok(const DecodedInstruction& insn,
                                          SsePfx mandatory) noexcept {
    const auto& px = insn.prefixes;
    return !px.lock && !px.vex && !px.evex &&
           (!px.rep || mandatory == SsePfx::F3) &&
           (!px.repne || mandatory == SsePfx::F2);
}

/// XMM0-XMM15; higher numbers are EVEX.
[[nodiscard]] inline bool is_sse_reg(const X86Operand& op) noexcept {
    return is_xmm(op) && op.reg < 16;
}

[[nodiscard]] inline ValueId sse_address(IrBuilder& b,
                                         const DecodedInstruction& insn,
                                         const X86Operand& mem, u64 next_rip) {
    return build_long_mode_ea(b, mem.mem, next_rip, insn.prefixes.address_size);
}

/// The second operand as a vector, or `kInvalidValue`. A scalar memory
/// operand arrives in the low lane with the rest zero.
[[nodiscard]] inline ValueId sse_read_source(IrBuilder& b,
                                             const DecodedInstruction& insn,
                                             const X86Operand& src, SseSrc kind,
                                             u64 next_rip) {
    if (is_xmm(src))
        return src.reg < 16 ? b.xmm_read(static_cast<u8>(src.reg)) : kInvalidValue;
    const OperandType want = kind == SseSrc::M128 ? OperandType::Mem128
                           : kind == SseSrc::M64  ? OperandType::Mem64
                                                  : OperandType::Mem32;
    if (src.type != want) return kInvalidValue;
    const ValueId address = sse_address(b, insn, src, next_rip);
    if (address == kInvalidValue) return kInvalidValue;
    switch (kind) {
    case SseSrc::M128: return b.load_aligned128(address, kMemFaultState);
    case SseSrc::M64:  return b.v_zext64(b.load(Type::I64, address, kMemFaultState));
    case SseSrc::M32:  return b.v_zext32(b.load(Type::I32, address, kMemFaultState));
    }
    return kInvalidValue;
}

/// Four 3-bit word lanes for `VecFn::Shuffle`: words 0-3 of operand 0, then
/// 4-7 of operand 1.
[[nodiscard]] constexpr u16 sse_word_lanes(u32 l0, u32 l1, u32 l2, u32 l3) noexcept {
    return static_cast<u16>(l0 | (l1 << 3) | (l2 << 6) | (l3 << 9));
}

}  // namespace vitreo::cpu::jit::ir
