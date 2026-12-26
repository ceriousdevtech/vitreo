// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_string_integer_registration.cpp
/// @brief strtol / strtoul / wcstol ... and the ato* / _wto* wrappers, plus
///        wcstombs, which the export table registers directly after them.
///
/// Split out of crt_string_registration.cpp. The UCRT-measured parser the whole
/// family shares lives in this file's anonymous namespace.

#include "winapi/msvcrt/text/crt_string_registration_internal.hpp"
#include "winapi/msvcrt/text/crt_wctype_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include <functional>

namespace vitreo::winapi::inline msvcrt {

namespace {

// ---------------------------------------------------------------------------
// The strtol family, as the UCRT implements it.
//
// One parser for strtol/strtoul/wcstol/wcstoul/strto(u)ll/_strto(u)i64/
// _wcsto(u)i64 and the ato*/_wto* wrappers. Behaviour measured by
// tools/oracle_probe/crt_ucrt_str_probe.c against ucrtbase:
//   * *endptr is a full pointer, written before parameter validation, and
//     points at the string start when no digits were converted;
//   * NULL string / base not in {0, 2..36} -> invalid-parameter handler,
//     errno EINVAL, result 0;
//   * overflow saturates (LONG_MAX/LONG_MIN/ULONG_MAX...) with ERANGE; the
//     unsigned forms NEGATE a "-" input modulo 2^N without ERANGE;
//   * the string is walked in guest memory with no length cap, and wide
//     strings are classified per UTF-16 unit: Unicode decimal digits
//     (fullwidth, Arabic-Indic, Devanagari, ...) are digits, other non-ASCII
//     units end the number (never folded onto a byte).
// ---------------------------------------------------------------------------
enum class CrtIntKind { I32, U32, I64, U64 };

/// Decimal value of a UTF-16 digit per the UCRT's wide digit table, or -1.
[[nodiscard]] int crt_wide_digit(u32 c) noexcept {
    static constexpr u32 kZeros[] = {
        0x0030, 0x0660, 0x06F0, 0x0966, 0x09E6, 0x0A66, 0x0AE6, 0x0B66,
        0x0C66, 0x0CE6, 0x0D66, 0x0E50, 0x0ED0, 0x0F20, 0x1040, 0x17E0,
        0x1810, 0xFF10};
    for (u32 z : kZeros) {
        if (c >= z && c <= z + 9) return static_cast<int>(c - z);
    }
    return -1;
}

struct CrtIntResult {
    u64 bits = 0;          ///< value to return (already saturated/negated)
    bool range_error = false;
    bool negative = false; ///< a '-' sign was consumed
    usize consumed = 0;    ///< code units consumed (0 if nothing converted)
};

[[nodiscard]] CrtIntResult crt_parse_integer_units(
    const std::function<i32(usize)>& unit_at, bool wide, int base,
    CrtIntKind kind) {
    CrtIntResult out;
    usize i = 0;
    auto unit = [&](usize k) -> i32 { return unit_at(k); };
    auto is_space = [&](i32 c) {
        if (c < 0) return false;
        if (!wide) return c == ' ' || (c >= 0x09 && c <= 0x0D);
        return (win_wctype_bits(static_cast<u32>(c)) & 0x08u) != 0;
    };
    auto digit_of = [&](i32 c) -> int {
        if (c < 0) return -1;
        int d = wide ? crt_wide_digit(static_cast<u32>(c))
                     : ((c >= '0' && c <= '9') ? c - '0' : -1);
        if (d < 0) {
            if (c >= 'a' && c <= 'z') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'Z') d = c - 'A' + 10;
        }
        return d;
    };
    while (is_space(unit(i))) ++i;
    bool negative = false;
    if (unit(i) == '-' || unit(i) == '+') {
        negative = unit(i) == '-';
        ++i;
    }
    if ((base == 0 || base == 16) && digit_of(unit(i)) == 0 &&
        (unit(i + 1) == 'x' || unit(i + 1) == 'X')) {
        if (digit_of(unit(i + 2)) >= 0 && digit_of(unit(i + 2)) < 16) {
            i += 2;
            base = 16;
        } else {
            // "0x" with no hex digit after it converts nothing: *endptr is
            // the string start, for base 0 and 16 alike, in msvcrt and the
            // UCRT ("0x", "0xg", " -0x" rows of crt_m1a_probe).
            return out;
        }
    } else if (base == 0) {
        base = digit_of(unit(i)) == 0 ? 8 : 10;
    }
    const bool is_signed = kind == CrtIntKind::I32 || kind == CrtIntKind::I64;
    const bool is64 = kind == CrtIntKind::I64 || kind == CrtIntKind::U64;
    const u64 umax = is64 ? ~u64{0} : u64{0xFFFFFFFFu};
    const u64 pos_limit = is_signed ? (umax >> 1) : umax;
    const u64 neg_limit = is_signed ? (umax >> 1) + 1 : umax;
    const u64 limit = negative ? neg_limit : pos_limit;
    u64 magnitude = 0;
    bool overflow = false;
    usize start = i;
    for (;; ++i) {
        const int d = digit_of(unit(i));
        if (d < 0 || d >= base) break;
        if (!overflow) {
            if (magnitude > (limit - static_cast<u64>(d)) / static_cast<u64>(base)) {
                overflow = true;
            } else {
                magnitude = magnitude * static_cast<u64>(base) + static_cast<u64>(d);
            }
        }
    }
    if (i == start) return out;  // nothing converted: endptr = string start
    out.consumed = i;
    out.negative = negative;
    if (overflow) {
        out.range_error = true;
        if (is_signed) out.bits = negative ? (0 - neg_limit) & umax : pos_limit;
        else out.bits = umax;
        return out;
    }
    out.bits = (negative ? (0 - magnitude) : magnitude) & umax;
    return out;
}

/// Parse the guest string at `str` (wide or narrow), store *end_ptr (a full
/// guest pointer; 0 = not requested), and apply the UCRT errno/validation
/// rules. Returns the value bits and whether the call is valid.
///
/// `strto_rules` selects the strto* family's measured contract
/// (tests/winapi/msvcrt/oracle/crt_m1a_probe "n" rows, x86 = x64, for
/// strtol/strtoul/wcstol/wcstoul/_strtoi64/_strtoui64, their _l twins and the
/// intmax forms):
///   * a NULL string sets errno EINVAL BEFORE the invalid-parameter handler
///     runs; a bad base runs the handler FIRST and sets errno after it;
///   * inside msvcrt.dll the 32-bit forms (long / unsigned long, narrow and
///     wide, plain and _l) store errno 0 on every call that does not fail,
///     and an unsigned overflow of a '-' input returns the NEGATED saturation
///     (-ULONG_MAX = 1) where the UCRT returns ULONG_MAX. msvcrt's 64-bit
///     forms keep the UCRT rules.
/// The ato*/_wto* wrappers keep the older rules (strto_rules = false).
[[nodiscard]] u64 crt_strto_integer(Marshaler& m, CrtMemoryManager& mem_mgr,
                                    GuestAddr str, GuestAddr end_ptr,
                                    int base, bool wide, CrtIntKind kind,
                                    bool strto_rules = false) {
    constexpr u32 EINVAL_VALUE = 22;
    constexpr u32 ERANGE_VALUE = 34;
    const bool msvcrt_long = strto_rules &&
        CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt &&
        (kind == CrtIntKind::I32 || kind == CrtIntKind::U32);
    if (end_ptr != 0) (void)m.write_ptr(end_ptr, str);
    if (msvcrt_long) mem_mgr.set_errno(0);
    if (str == 0 || base == 1 || base < 0 || base > 36) {
        if (strto_rules && str != 0) {
            (void)mem_mgr.invalid_parameter();
            mem_mgr.set_errno(EINVAL_VALUE);
            return 0;
        }
        mem_mgr.set_errno(EINVAL_VALUE);
        (void)mem_mgr.invalid_parameter();
        return 0;
    }
    auto unit_at = [&m, str, wide](usize k) -> i32 {
        if (wide) {
            auto r = m.memory().read_u16(str + static_cast<GuestAddr>(k * 2));
            return r.is_ok() && r.value() != 0 ? static_cast<i32>(r.value()) : -1;
        }
        auto r = m.memory().read_u8(str + static_cast<GuestAddr>(k));
        return r.is_ok() && r.value() != 0 ? static_cast<i32>(r.value()) : -1;
    };
    CrtIntResult r = crt_parse_integer_units(unit_at, wide, base, kind);
    if (r.range_error) mem_mgr.set_errno(ERANGE_VALUE);
    if (msvcrt_long && r.range_error && r.negative && kind == CrtIntKind::U32) {
        r.bits = (0 - r.bits) & 0xFFFFFFFFu;
    }
    if (end_ptr != 0 && r.consumed != 0) {
        (void)m.write_ptr(end_ptr,
                          str + static_cast<GuestAddr>(wide ? r.consumed * 2 : r.consumed));
    }
    return r.bits;
}

/// Store a parsed integer as the function's return value.
void crt_return_integer(Marshaler& m, u64 bits, CrtIntKind kind) {
    if (kind == CrtIntKind::I64 || kind == CrtIntKind::U64) {
        m.set_return_i64(bits);
    } else if (kind == CrtIntKind::I32) {
        // long: sign-extended in RAX so a 64-bit read of EAX's value agrees.
        m.set_return(static_cast<u64>(static_cast<i64>(static_cast<i32>(bits))));
    } else {
        m.set_return(static_cast<u32>(bits));
    }
}

// The strtol family and the ato*/_wto* wrappers share one UCRT-measured
// parser (crt_strto_integer): full-width endptr, EINVAL + invalid-parameter handler
// for NULL/bad base, saturation with ERANGE, per-unit wide digits.
template <bool Wide, CrtIntKind Kind>
void crt_strto_export(Marshaler& m, CrtMemoryManager& mem_mgr) {
    constexpr bool wide = Wide;
    constexpr CrtIntKind kind = Kind;
    const u64 bits = crt_strto_integer(
        m, mem_mgr, m.arg_ptr(0), m.arg_ptr(1),
        static_cast<int>(static_cast<i32>(m.arg(2))), wide, kind,
        true);
    crt_return_integer(m, bits, kind);
}

// atoi(s) is strtol(s, NULL, 10) with int saturation; the UCRT reports
// ERANGE on overflow and EINVAL (via the handler) on NULL.
template <bool Wide, CrtIntKind Kind>
void crt_ato_export(Marshaler& m, CrtMemoryManager& mem_mgr) {
    constexpr bool wide = Wide;
    constexpr CrtIntKind kind = Kind;
    const u64 bits = crt_strto_integer(
        m, mem_mgr, m.arg_ptr(0), 0, 10, wide, kind);
    crt_return_integer(m, bits, kind);
}

// size_t wcstombs(char* destination, const wchar_t* source, size_t count)
void crt_wcstombs(Marshaler& m, CrtMemoryManager& mem_mgr) {
    constexpr u32 EILSEQ_VALUE = 42;
    const GuestAddr destination = m.arg_ptr(0);
    const GuestAddr source = m.arg_ptr(1);
    const usize count = static_cast<usize>(m.arg(2));
    const u64 fail = static_cast<u64>(static_cast<usize>(-1));
    if (source == 0) {
        mem_mgr.set_errno(EILSEQ_VALUE);
        m.set_return(fail);
        return;
    }
    usize converted = 0;
    for (;; ++converted) {
        auto value = m.read_u16(source + converted * 2);
        if (value.is_err()) {
            mem_mgr.set_errno(EILSEQ_VALUE);
            m.set_return(fail);
            return;
        }
        if (value.value() == 0) {
            if (destination != 0 && converted < count) {
                (void)m.write_u8(destination + converted, 0);
            }
            m.set_return(static_cast<u64>(converted));
            return;
        }
        if (value.value() > 0xFF) {
            mem_mgr.set_errno(EILSEQ_VALUE);
            m.set_return(fail);
            return;
        }
        if (destination != 0) {
            if (converted >= count) {
                m.set_return(static_cast<u64>(converted));
                return;
            }
            (void)m.write_u8(destination + converted,
                             static_cast<u8>(value.value()));
        }
    }
}

constexpr ExportRow<CrtMemoryManager> kIntegerConversionExports[] = {
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::I32>>("strtol", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::U32>>("strtoul", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::I32>>("wcstol", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::U32>>("wcstoul", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::I64>>("_strtoi64", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::I64>>("strtoll", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::U64>>("_strtoui64", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::U64>>("strtoull", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::I64>>("_wcstoi64", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::I64>>("wcstoll", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::U64>>("_wcstoui64", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::U64>>("wcstoull", 0, 0),
    row<CrtMemoryManager, crt_ato_export<false, CrtIntKind::I32>>("atoi", 0, 0),
    row<CrtMemoryManager, crt_ato_export<false, CrtIntKind::I32>>("atol", 0, 0),
    row<CrtMemoryManager, crt_ato_export<false, CrtIntKind::I64>>("atoll", 0, 0),
    row<CrtMemoryManager, crt_ato_export<false, CrtIntKind::I64>>("_atoi64", 9, 0),
    row<CrtMemoryManager, crt_ato_export<true, CrtIntKind::I32>>("_wtoi", 7, 0),
    row<CrtMemoryManager, crt_ato_export<true, CrtIntKind::I32>>("_wtol", 8, 0),
    row<CrtMemoryManager, crt_ato_export<true, CrtIntKind::I64>>("_wtoll", 0, 0),
    row<CrtMemoryManager, crt_ato_export<true, CrtIntKind::I64>>("_wtoi64", 10, 0),
    row<CrtMemoryManager, crt_wcstombs>("wcstombs", 0, 0),
};

// The intmax forms and the _l forms of the strtol family: the same
// measured parser and rules as strtol (crt_strto_integer, strto_rules;
// crt_m1a_probe "n" rows). intmax_t is 64-bit at both widths. Vitreo's CRT
// locale is only "C" (_create_locale hands out nothing else), so the
// _locale_t argument -- NULL or a _create_locale handle -- changes
// nothing, exactly as the probe measured for NULL vs a "C" locale.
// Each name reaches only the DLLs whose Windows export table has it
// (apply_*_windows_ordinals): msvcrt.dll lacks the intmax and ll forms.
constexpr ExportRow<CrtMemoryManager> kIntegerConversionLExports[] = {
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::I64>>("strtoimax", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::U64>>("strtoumax", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::I64>>("wcstoimax", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::U64>>("wcstoumax", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::I32>>("_strtol_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::U32>>("_strtoul_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::I64>>("_strtoi64_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::U64>>("_strtoui64_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::I64>>("_strtoll_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::U64>>("_strtoull_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::I64>>("_strtoimax_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<false, CrtIntKind::U64>>("_strtoumax_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::I32>>("_wcstol_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::U32>>("_wcstoul_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::I64>>("_wcstoi64_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::U64>>("_wcstoui64_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::I64>>("_wcstoll_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::U64>>("_wcstoull_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::I64>>("_wcstoimax_l", 0, 0),
    row<CrtMemoryManager, crt_strto_export<true, CrtIntKind::U64>>("_wcstoumax_l", 0, 0),
};

} // namespace

void add_crt_integer_conversion_exports(DllExports& exports,
                                        CrtMemoryManager& mem_mgr) {
    append_rows(exports, kIntegerConversionExports, mem_mgr);
}

void add_crt_integer_conversion_l_exports(DllExports& exports,
                                          CrtMemoryManager& mem_mgr) {
    append_rows(exports, kIntegerConversionLExports, mem_mgr);
}

} // namespace vitreo::winapi::msvcrt
