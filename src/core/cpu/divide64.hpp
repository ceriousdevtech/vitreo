// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "core/cpu/state/cpu_state.hpp"

#include <limits>

namespace vitreo::cpu {

namespace detail {
inline void commit_divide64(CpuState& cpu, u64 low, u64 divisor, u64 quotient) noexcept {
    // The exact remainder fits in 64 bits. Unsigned subtraction gives its
    // bit pattern from the original low half and avoids a second division.
    const u64 remainder = low - quotient * divisor;
    cpu.gpr.set64(static_cast<u8>(RegIndex::RAX), quotient);
    cpu.gpr.set64(static_cast<u8>(RegIndex::RDX), remainder);
}

// Keep software division out of the native-width path's stack frame.
template <bool Signed>
[[gnu::noinline]] inline bool divide_wide(CpuState& cpu, u64 high, u64 low,
                                          u64 divisor_bits) noexcept {
    using u128 = unsigned __int128;
    const u128 dividend_bits = (u128{high} << 64) | low;
    u64 quotient;
    if constexpr (Signed) {
        const i64 divisor = static_cast<i64>(divisor_bits);
        constexpr i64 min = std::numeric_limits<i64>::min();
        constexpr i64 max = std::numeric_limits<i64>::max();
        // This quotient overflows the guest result and the C++ intermediate.
        if (divisor == -1 && high == static_cast<u64>(min) && low == 0) return false;
        const auto wide = static_cast<__int128>(dividend_bits) / divisor;
        if (wide < min || wide > max) return false;
        quotient = static_cast<u64>(wide);
    } else {
        quotient = static_cast<u64>(dividend_bits / divisor_bits);
    }
    commit_divide64(cpu, low, divisor_bits, quotient);
    return true;
}
} // namespace detail

/// Intel SDM Vol. 2, DIV/IDIV r/m64. Return false for #DE before writing
/// either implicit destination. The caller owns operand fetch and delivery.
template <bool Signed>
[[nodiscard]] inline bool divide_rdx_rax(CpuState& cpu, u64 divisor_bits) noexcept {
    constexpr u8 rax = static_cast<u8>(RegIndex::RAX);
    constexpr u8 rdx = static_cast<u8>(RegIndex::RDX);
    const u64 low = cpu.gpr.get64(rax);
    const u64 high = cpu.gpr.get64(rdx);
    u64 quotient;
    if constexpr (Signed) {
        const i64 divisor = static_cast<i64>(divisor_bits);
        if (divisor == 0) return false;
        const i64 narrow = static_cast<i64>(low);
        if (high != (narrow < 0 ? ~u64{0} : u64{0})) {
            return detail::divide_wide<true>(cpu, high, low, divisor_bits);
        }
        if (narrow == std::numeric_limits<i64>::min() && divisor == -1) return false;
        quotient = static_cast<u64>(narrow / divisor);
    } else {
        // The quotient fits precisely when the high half is below the divisor.
        // This also rejects zero, including a zero dividend.
        if (high >= divisor_bits) return false;
        if (high != 0) {
            return detail::divide_wide<false>(cpu, high, low, divisor_bits);
        }
        quotient = low / divisor_bits;
    }
    detail::commit_divide64(cpu, low, divisor_bits, quotient);
    return true;
}

} // namespace vitreo::cpu
