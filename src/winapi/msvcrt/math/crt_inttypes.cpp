// SPDX-License-Identifier: LGPL-2.1-only
/// @file crt_inttypes.cpp
/// @brief intmax_t imaxabs(intmax_t), imaxdiv_t imaxdiv(intmax_t, intmax_t).
///
/// Contract: Learn "imaxabs", "imaxdiv"; SDK ucrt inttypes.h (intmax_t is
/// long long; imaxdiv_t is { intmax_t quot, rem; }, 16 bytes, so both ABIs
/// return it through a hidden pointer passed first and return that pointer).
/// Measured (tools/oracle_probe/crt_fenv_mktemp_probe.c): division truncates
/// (-7/2 = -3 r -1, 7/-2 = -3 r 1), imaxabs(INTMAX_MIN) is INTMAX_MIN. A zero
/// divisor, or INTMAX_MIN / -1, is the divide instruction's fault (#DE:
/// STATUS_INTEGER_DIVIDE_BY_ZERO / STATUS_INTEGER_OVERFLOW), as the CRT's
/// compiled IDIV raises.

#include "winapi/msvcrt/math/crt_inttypes.hpp"

#include "core/cpu/state/cpu_state.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

#include <cstdint>

namespace vitreo::winapi::inline msvcrt {

namespace {

/// A 64-bit argument: x64 register/stack index @p x64_index, or the two x86
/// stack slots starting at @p x86_slot.
i64 arg64(Marshaler& m, usize x64_index, usize x86_slot) {
    if (m.cpu_is_64bit()) return static_cast<i64>(m.arg(x64_index));
    return static_cast<i64>(static_cast<u64>(m.arg32(x86_slot)) | (static_cast<u64>(m.arg32(x86_slot + 1)) << 32));
}

void raise_divide_fault(Marshaler& m, u32 code) {
    if (auto* cpu = m.cpu()) {
        cpu->pending_raise.active = true;
        cpu->pending_raise.from_helper = false;
        cpu->pending_raise.code = code;
        cpu->pending_raise.flags = 0;
        cpu->pending_raise.num_args = 0;
    }
}

// intmax_t imaxabs(intmax_t n)
void ucrt_imaxabs(Marshaler& m) {
    const i64 n = arg64(m, 0, 0);
    const u64 magnitude = n < 0 ? 0 - static_cast<u64>(n) : static_cast<u64>(n);
    m.set_return_i64(magnitude);
}

// imaxdiv_t imaxdiv(intmax_t numer, intmax_t denom)
void ucrt_imaxdiv(Marshaler& m) {
    const bool x64 = m.cpu_is_64bit();
    const GuestAddr out = x64 ? m.arg_ptr(0) : m.arg32(0);
    const i64 numer = arg64(m, 1, 1);
    const i64 denom = arg64(m, 2, 3);
    if (denom == 0) return raise_divide_fault(m, 0xC0000094u);
    if (denom == -1 && numer == INT64_MIN) return raise_divide_fault(m, 0xC0000095u);
    if (m.write_u64(out, static_cast<u64>(numer / denom)).is_err() ||
        m.write_u64(out + 8, static_cast<u64>(numer % denom)).is_err()) {
        (void)m.raise_access_violation(true, out);
        return;
    }
    m.set_return(out);
}

constexpr ExportRow<void> kUcrtInttypesExports[] = {
    row<void, ucrt_imaxabs>("imaxabs", 0, 0),
    row<void, ucrt_imaxdiv>("imaxdiv", 0, 0),
};

}  // namespace

void add_ucrt_inttypes_exports(DllExports& exports) {
    append_rows(exports, kUcrtInttypesExports);
}

} // namespace vitreo::winapi::msvcrt
