/// @file ntdll_crt.cpp
/// @brief ntdll.dll's CRT: memory and string functions, ctype, integer
///        conversions, multibyte conversion, path splitting, search and sort.
///        Contract: tests/winapi/ntdll/oracle/ntdll_crt_probe.c run on
///        Windows 10.0.26200 (see ntdll_crt.hpp for the measured rules).

#include "winapi/system/ntdll/ntdll_crt.hpp"
#include "winapi/system/ntdll/ntdll_crt_internal.hpp"

#include "winapi/core/export_table.hpp"

#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/msvcrt/memory/vcruntime_interpose.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace vitreo::winapi::ntdll_crt {
namespace detail {

namespace {
#include "winapi/system/ntdll/ntdll_crt_ctype.inc"
}  // namespace

GuestAddr errno_address(Marshaler& m) {
    if (!m.has_cpu()) return 0;
    const auto* cpu = m.cpu();
    return cpu->is_64bit() ? static_cast<GuestAddr>(cpu->seg.gs_desc.base + kErrnoTebOffset64)
                           : static_cast<GuestAddr>(cpu->seg.fs_desc.base + kErrnoTebOffset32);
}

void set_errno(Marshaler& m, u32 value) {
    const GuestAddr a = errno_address(m);
    if (a != 0) (void)m.memory().write_u32(a, value);
}

u16 ctype_mask(u8 c) noexcept { return kCtype[c]; }

u16 wctype_mask(u16 c) noexcept { return c < 256 ? kWctype[c] : 0; }

u16 downcase_latin1(u16 c) noexcept {
    // Measured: +0x20 for A-Z, U+00C0-U+00D6 and U+00D8-U+00DE; nothing else.
    if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7)) return c + 0x20;
    return c;
}

u8 upper_char_acp(u8 c) noexcept {
    // RtlUpperChar: through the ANSI code page and the Unicode upcase table;
    // a result with no exact byte in the code page leaves the byte alone
    // (measured: 0xB5 MICRO SIGN stays, 0xFF -> 0x9F in code page 1252).
    if (c < 0x80) return (c >= 'a' && c <= 'z') ? static_cast<u8>(c - 0x20) : c;
    u16 wide = 0;
    const auto in = codepage::multi_byte_to_wide(codepage::kCpAcp, 0, &c, 1, &wide, 1);
    if (!in.ok() || in.count != 1) return c;
    const u16 up = rtl_upcase(wide);
    if (up == wide) return c;
    u8 out[4] = {};
    const auto back = codepage::wide_to_multi_byte(codepage::kCpAcp, 0x400 /*WC_NO_BEST_FIT_CHARS*/,
                                             &up, 1, out, sizeof out, nullptr, true);
    if (!back.ok() || back.count != 1 || back.used_default) return c;
    return out[0];
}

namespace {

/// _TRUNCATE ((size_t)-1) as the guest passes it.
bool is_truncate(Mem& g, u64 v) { return v == (g.m().cpu_is_64bit() ? ~u64{0} : 0xFFFFFFFFull); }

u64 cu(bool wide) { return wide ? 2 : 1; }

// ---- secure string templates (UCRT tcs*_s without errno or the handler) ----

u32 copy_s(Mem& g, bool wide, GuestAddr dst, u64 size, GuestAddr src) {
    if (dst == 0 || size == 0) return kEINVAL;
    if (src == 0) { g.wc(dst, wide, 0); return kEINVAL; }
    u64 i = 0;
    for (;;) {
        const u32 c = g.rc(src + i * cu(wide), wide);
        g.wc(dst + i * cu(wide), wide, c);
        ++i;
        if (c == 0) return 0;
        if (i == size) break;
    }
    g.wc(dst, wide, 0);
    return kERANGE;
}

u32 cat_s(Mem& g, bool wide, GuestAddr dst, u64 size, GuestAddr src) {
    if (dst == 0 || size == 0) return kEINVAL;
    if (src == 0) { g.wc(dst, wide, 0); return kEINVAL; }
    u64 p = 0;
    while (p < size && g.rc(dst + p * cu(wide), wide) != 0) ++p;
    if (p == size) { g.wc(dst, wide, 0); return kEINVAL; }
    u64 i = 0;
    for (;;) {
        const u32 c = g.rc(src + i * cu(wide), wide);
        g.wc(dst + (p + i) * cu(wide), wide, c);
        ++i;
        if (c == 0) return 0;
        if (p + i == size) break;
    }
    g.wc(dst, wide, 0);
    return kERANGE;
}

u32 ncopy_s(Mem& g, bool wide, GuestAddr dst, u64 size, GuestAddr src, u64 count) {
    if (count == 0 && dst == 0 && size == 0) return 0;
    if (dst == 0 || size == 0) return kEINVAL;
    if (count == 0) { g.wc(dst, wide, 0); return 0; }
    if (src == 0) { g.wc(dst, wide, 0); return kEINVAL; }
    u64 avail = size, i = 0;
    if (is_truncate(g, count)) {
        for (;;) {
            const u32 c = g.rc(src + i * cu(wide), wide);
            g.wc(dst + i * cu(wide), wide, c);
            ++i;
            if (c == 0) return 0;
            if (--avail == 0) break;
        }
        g.wc(dst + (size - 1) * cu(wide), wide, 0);
        return kSTRUNCATE;
    }
    u64 left = count;
    for (;;) {
        const u32 c = g.rc(src + i * cu(wide), wide);
        g.wc(dst + i * cu(wide), wide, c);
        ++i;
        if (c == 0) return 0;
        if (--avail == 0) break;
        if (--left == 0) {
            g.wc(dst + i * cu(wide), wide, 0);
            return 0;
        }
    }
    g.wc(dst, wide, 0);
    return kERANGE;
}

u32 ncat_s(Mem& g, bool wide, GuestAddr dst, u64 size, GuestAddr src, u64 count) {
    if (count == 0 && dst == 0 && size == 0) return 0;
    if (dst == 0 || size == 0) return kEINVAL;
    if (src == 0 && count != 0) { g.wc(dst, wide, 0); return kEINVAL; }
    u64 p = 0;
    while (p < size && g.rc(dst + p * cu(wide), wide) != 0) ++p;
    if (p == size) { g.wc(dst, wide, 0); return kEINVAL; }
    u64 avail = size - p, i = 0;
    if (is_truncate(g, count)) {
        for (;;) {
            const u32 c = g.rc(src + i * cu(wide), wide);
            g.wc(dst + (p + i) * cu(wide), wide, c);
            ++i;
            if (c == 0) return 0;
            if (--avail == 0) break;
        }
        g.wc(dst + (size - 1) * cu(wide), wide, 0);
        return kSTRUNCATE;
    }
    u64 left = count;
    if (left == 0) { g.wc(dst + p * cu(wide), wide, 0); return 0; }
    for (;;) {
        const u32 c = g.rc(src + i * cu(wide), wide);
        g.wc(dst + (p + i) * cu(wide), wide, c);
        ++i;
        if (c == 0) return 0;
        if (--avail == 0) break;
        if (--left == 0) {
            g.wc(dst + (p + i) * cu(wide), wide, 0);
            return 0;
        }
    }
    g.wc(dst, wide, 0);
    return kERANGE;
}

/// _strlwr_s / _strupr_s and wide: dst NULL -> EINVAL; no terminator within
/// size -> dst[0] = 0, EINVAL (size 0 included).
u32 case_s(Mem& g, bool wide, GuestAddr dst, u64 size, bool upper) {
    if (dst == 0) return kEINVAL;
    u64 n = 0;
    while (n < size && g.rc(dst + n * cu(wide), wide) != 0) ++n;
    if (n >= size) { g.wc(dst, wide, 0); return kEINVAL; }
    for (u64 i = 0; i < n; ++i) {
        const u32 c = g.rc(dst + i * cu(wide), wide);
        const u32 r = upper ? ascii_upper(c) : ascii_lower(c);
        if (r != c) g.wc(dst + i * cu(wide), wide, r);
    }
    return 0;
}

/// _strset_s(dst, size, c) and wide.
u32 set_s(Mem& g, bool wide, GuestAddr dst, u64 size, u32 value) {
    if (dst == 0) return kEINVAL;
    u64 avail = size, i = 0;
    while (g.rc(dst + i * cu(wide), wide) != 0 && avail != 0 && --avail > 0) {
        g.wc(dst + i * cu(wide), wide, value);
        ++i;
    }
    if (avail == 0) { g.wc(dst, wide, 0); return kEINVAL; }
    return 0;
}

/// _strnset_s(dst, size, c, count) and wide.
u32 nset_s(Mem& g, bool wide, GuestAddr dst, u64 size, u32 value, u64 count) {
    if (count == 0 && dst == 0 && size == 0) return 0;
    if (dst == 0) return kEINVAL;
    u64 avail = size, i = 0;
    while (g.rc(dst + i * cu(wide), wide) != 0 && count != 0 && avail != 0 && --avail > 0) {
        g.wc(dst + i * cu(wide), wide, value);
        ++i;
        --count;
    }
    if (count == 0) {
        while (avail > 0 && g.rc(dst + i * cu(wide), wide) != 0) { ++i; --avail; }
    }
    if (avail == 0) { g.wc(dst, wide, 0); return kEINVAL; }
    return 0;
}

// ---- integer parsing --------------------------------------------------------

bool c_space(u32 c) { return c == ' ' || (c >= 9 && c <= 13); }

/// White space before a number: ASCII for char; iswspace (U+0009-U+000D,
/// U+0020, U+00A0) for wchar_t (measured wcstol_skip).
bool num_space(u32 c, bool wide) { return wide ? (wctype_mask(static_cast<u16>(c)) & 8) != 0 : c_space(c); }

/// A digit's value in base 36, or 0xFF: ASCII 0-9 A-Z a-z, and for wchar_t
/// the Unicode decimal digit runs (measured wcstol_digit36).
u32 digit_value(u32 c, bool wide) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    if (wide) {
        for (const auto& r : kWideDigitRuns) {
            if (c >= r.first && c <= r.last) return r.value + (c - r.first);
        }
    }
    return 0xFF;
}

/// The ntdll strtoxl / wcstoxl / _wcstoi64 core. @p bits 32 or 64.
u64 parse_integer(Mem& g, bool wide, GuestAddr s, GuestAddr endptr, int base, bool is_unsigned,
                  unsigned bits, bool set_errno_on_overflow, bool& overflow) {
    overflow = false;
    const u64 umax = bits == 64 ? ~u64{0} : 0xFFFFFFFFull;
    // Measured: a NULL string returns 0 (and *endptr = NULL).
    if (s == 0) {
        if (endptr) g.wptr(endptr, 0);
        return 0;
    }
    GuestAddr p = s;
    u32 c = g.rc(p, wide);
    p += cu(wide);
    while (num_space(c, wide)) { c = g.rc(p, wide); p += cu(wide); }
    bool neg = false;
    if (c == '-') { neg = true; c = g.rc(p, wide); p += cu(wide); }
    else if (c == '+') { c = g.rc(p, wide); p += cu(wide); }
    if (base < 0 || base == 1 || base > 36) {
        if (endptr) g.wptr(endptr, s);
        return 0;
    }
    if (base == 0) {
        if (digit_value(c, wide) != 0) base = 10;
        else {
            const u32 n = g.rc(p, wide);
            base = (n == 'x' || n == 'X') ? 16 : 8;
        }
    }
    if (base == 16 && digit_value(c, wide) == 0) {
        const u32 n = g.rc(p, wide);
        if (n == 'x' || n == 'X') {
            c = g.rc(p + cu(wide), wide);
            p += 2 * cu(wide);
        }
    }
    const u64 maxval = umax / static_cast<u64>(base);
    u64 number = 0;
    bool any = false;
    for (;;) {
        const u32 digit = digit_value(c, wide);
        if (digit >= static_cast<u32>(base)) break;
        any = true;
        if (number < maxval || (number == maxval && digit <= umax % static_cast<u64>(base))) {
            number = number * static_cast<u64>(base) + digit;
        } else {
            overflow = true;
        }
        c = g.rc(p, wide);
        p += cu(wide);
    }
    p -= cu(wide);  // back up to the character that stopped the scan
    if (!any) {
        if (endptr) g.wptr(endptr, s);
        return 0;
    }
    const u64 smax = umax >> 1;
    if (!overflow && !is_unsigned) {
        if ((neg && number > smax + 1) || (!neg && number > smax)) overflow = true;
    }
    if (overflow) {
        if (set_errno_on_overflow) set_errno(g.m(), kERANGE);
        if (is_unsigned) number = umax;
        else number = neg ? smax + 1 : smax;
        if (!is_unsigned) neg = false;
    }
    if (endptr) g.wptr(endptr, p);
    if (neg) number = (~number + 1) & umax;
    return number;
}

/// atoi / atol / _wtoi / _wtol: no overflow check (measured wrap-around).
u32 atoi_wrap(Mem& g, bool wide, GuestAddr s) {
    if (s == 0) return 0;  // measured: no fault
    GuestAddr p = s;
    u32 c = g.rc(p, wide);
    while (num_space(c, wide)) { p += cu(wide); c = g.rc(p, wide); }
    const u32 sign = c;
    if (c == '-' || c == '+') { p += cu(wide); c = g.rc(p, wide); }
    u32 total = 0;
    while (digit_value(c, wide) < 10) {
        total = total * 10 + digit_value(c, wide);
        p += cu(wide);
        c = g.rc(p, wide);
    }
    return sign == '-' ? ~total + 1 : total;
}

// ---- integer formatting -------------------------------------------------------

// ---- path splitting -----------------------------------------------------------

struct PathParts {
    usize drive_len = 0, dir_end = 0, fname_end = 0, total = 0;
};

PathParts split_path(const std::vector<u16>& p) {
    PathParts r;
    r.total = p.size();
    usize i = 0;
    if (p.size() >= 2 && p[1] == ':') { r.drive_len = 2; i = 2; }
    usize last_sep = std::string::npos, last_dot = std::string::npos;
    for (usize k = i; k < p.size(); ++k) {
        if (p[k] == '\\' || p[k] == '/') last_sep = k;
        else if (p[k] == '.') last_dot = k;
    }
    r.dir_end = last_sep == std::string::npos ? i : last_sep + 1;
    if (last_dot != std::string::npos && last_dot >= r.dir_end) r.fname_end = last_dot;
    else r.fname_end = p.size();
    return r;
}


/// What the string exports captured at registration, by value: the guest's
/// bitness and the guest-call service (qsort/bsearch comparators).
struct StringExportCtx {
    bool is64;
    decltype(Services::call_guest) caller;
    i32 call2(GuestAddr fn, u64 a, u64 c) const {
        const u64 args[2] = {a, c};
        return caller ? static_cast<i32>(static_cast<u32>(caller(fn, args, 2))) : 0;
    }
    i32 call3(GuestAddr fn, u64 ctx, u64 a, u64 c) const {
        const u64 args[3] = {ctx, a, c};
        return caller ? static_cast<i32>(static_cast<u32>(caller(fn, args, 3))) : 0;
    }
};

/// Builder::add's wrapper as a row: the export runs under guarded().
template <void (*F)(Marshaler&)>
void guarded_export(Marshaler& m) { guarded(m, [&] { F(m); }); }
template <void (*F)(Marshaler&, StringExportCtx&)>
void guarded_export_ctx(Marshaler& m, StringExportCtx& cx) { guarded(m, [&] { F(m, cx); }); }

// ---- memory: the host bodies shared with msvcrt (pure functions, measured
// identical: memchr compares (unsigned char)c, memcmp is unsigned) ----
// Registered without guarded(), as before.
template <vcrt::Fn fn>
void ntdll_vcrt_body(Marshaler& m) { vcrt::run_body(fn, m); }

// _errno: the calling thread's TEB.TlsSlots[16].
void ntdll__errno(Marshaler& m) {
    ret_ptr(m, errno_address(m));
}

void ntdll_memcpy_s(Marshaler& m) {
    Mem g(m);
    const GuestAddr dst = arg_z(m, 0), src = arg_z(m, 2);
    const u64 size = arg_z(m, 1), count = arg_z(m, 3);
    if (count == 0) return ret_int(m, 0);
    if (dst == 0) return ret_int(m, kEINVAL);
    if (src == 0 || size < count) {
        if (auto f = vcrt::fill_bytes(g.memory(), dst, 0, size)) t_fault = {true, f->address, true};
        return ret_int(m, src == 0 ? kEINVAL : kERANGE);
    }
    if (auto f = vcrt::move_bytes(g.memory(), dst, src, count)) t_fault = {true, f->address, f->write};
    ret_int(m, 0);
}

void ntdll_memmove_s(Marshaler& m) {
    Mem g(m);
    const GuestAddr dst = arg_z(m, 0), src = arg_z(m, 2);
    const u64 size = arg_z(m, 1), count = arg_z(m, 3);
    if (count == 0) return ret_int(m, 0);
    if (dst == 0 || src == 0) return ret_int(m, kEINVAL);
    if (size < count) return ret_int(m, kERANGE);
    if (auto f = vcrt::move_bytes(g.memory(), dst, src, count)) t_fault = {true, f->address, f->write};
    ret_int(m, 0);
}

void ntdll__memccpy(Marshaler& m) {
    Mem g(m);
    const GuestAddr dst = arg_z(m, 0), src = arg_z(m, 1);
    const u8 c = static_cast<u8>(m.arg(2));
    const u64 count = arg_z(m, 3);
    for (u64 i = 0; i < count && !Mem::faulted(); ++i) {
        const u8 v = g.r8(src + i);
        g.w8(dst + i, v);
        if (v == c) return ret_ptr(m, dst + i + 1);
    }
    ret_ptr(m, 0);
}

void ntdll__memicmp(Marshaler& m, StringExportCtx& cx) {
    Mem g(m);
    const GuestAddr a = arg_z(m, 0), bb = arg_z(m, 1);
    const u64 n = arg_z(m, 2);
    for (u64 i = 0; i < n && !Mem::faulted(); ++i) {
        const u32 x = ascii_lower(g.r8(a + i)), y = ascii_lower(g.r8(bb + i));
        if (x != y) {
            // x86 ntdll returns -1/1; x64 the difference (measured).
            return ret_int(m, cx.is64 ? static_cast<u32>(static_cast<i32>(x) - static_cast<i32>(y))
                                      : (x < y ? 0xFFFFFFFFu : 1u));
        }
    }
    ret_int(m, 0);
}

template <bool wide>
void ntdll_strlen(Marshaler& m) {
    Mem g(m); ret_ptr(m, g.len(arg_z(m, 0), wide));
}

template <bool wide>
void ntdll_strnlen(Marshaler& m) {
    Mem g(m);
    const GuestAddr s = arg_z(m, 0);
    const u64 max = arg_z(m, 1);
    u64 n = 0;
    while (n < max && g.rc(s + n * cu(wide), wide) != 0) ++n;
    ret_ptr(m, n);
}

template <bool wide>
void ntdll_strcpy(Marshaler& m) {
    Mem g(m);
    const GuestAddr d = arg_z(m, 0), s = arg_z(m, 1);
    for (u64 i = 0;; ++i) {
        const u32 c = g.rc(s + i * cu(wide), wide);
        g.wc(d + i * cu(wide), wide, c);
        if (c == 0) break;
    }
    ret_ptr(m, d);
}

template <bool wide>
void ntdll_strcat(Marshaler& m) {
    Mem g(m);
    const GuestAddr d = arg_z(m, 0), s = arg_z(m, 1);
    const u64 p = g.len(d, wide);
    for (u64 i = 0;; ++i) {
        const u32 c = g.rc(s + i * cu(wide), wide);
        g.wc(d + (p + i) * cu(wide), wide, c);
        if (c == 0) break;
    }
    ret_ptr(m, d);
}

template <bool wide>
void ntdll_strncpy(Marshaler& m) {
    Mem g(m);
    const GuestAddr d = arg_z(m, 0), s = arg_z(m, 1);
    const u64 n = arg_z(m, 2);
    u64 i = 0;
    for (; i < n; ++i) {
        const u32 c = g.rc(s + i * cu(wide), wide);
        if (c == 0) break;
        g.wc(d + i * cu(wide), wide, c);
    }
    for (; i < n && !Mem::faulted(); ++i) g.wc(d + i * cu(wide), wide, 0);
    ret_ptr(m, d);
}

template <bool wide>
void ntdll_strncat(Marshaler& m) {
    Mem g(m);
    const GuestAddr d = arg_z(m, 0), s = arg_z(m, 1);
    const u64 n = arg_z(m, 2);
    const u64 p = g.len(d, wide);
    u64 i = 0;
    for (; i < n; ++i) {
        const u32 c = g.rc(s + i * cu(wide), wide);
        if (c == 0) break;
        g.wc(d + (p + i) * cu(wide), wide, c);
    }
    g.wc(d + (p + i) * cu(wide), wide, 0);
    ret_ptr(m, d);
}

template <bool wide>
void ntdll_strcmp(Marshaler& m) {
    Mem g(m);
    const GuestAddr a = arg_z(m, 0), s = arg_z(m, 1);
    for (u64 i = 0;; ++i) {
        const u32 x = g.rc(a + i * cu(wide), wide), y = g.rc(s + i * cu(wide), wide);
        if (x != y) return ret_int(m, x < y ? 0xFFFFFFFFu : 1u);
        if (x == 0) return ret_int(m, 0);
    }
}

template <bool wide>
void ntdll_strncmp(Marshaler& m) {
    Mem g(m);
    const GuestAddr a = arg_z(m, 0), s = arg_z(m, 1);
    const u64 n = arg_z(m, 2);
    for (u64 i = 0; i < n; ++i) {
        const u32 x = g.rc(a + i * cu(wide), wide), y = g.rc(s + i * cu(wide), wide);
        if (x != y) {
            // wcsncmp returns the difference of the units, strncmp -1/1.
            if (wide) return ret_int(m, x - y);
            return ret_int(m, x < y ? 0xFFFFFFFFu : 1u);
        }
        if (x == 0) break;
    }
    ret_int(m, 0);
}

template <bool wide>
bool in_set(Mem& g, GuestAddr set, u32 c) {
    for (u64 k = 0;; ++k) {
        const u32 s = g.rc(set + k * cu(wide), wide);
        if (s == 0) return false;
        if (s == c) return true;
    }
}

template <bool wide>
void ntdll_strspn(Marshaler& m) {
    Mem g(m);
    const GuestAddr s = arg_z(m, 0), set = arg_z(m, 1);
    u64 i = 0;
    for (;; ++i) {
        const u32 c = g.rc(s + i * cu(wide), wide);
        if (c == 0 || !in_set<wide>(g, set, c)) break;
    }
    ret_ptr(m, i);
}

template <bool wide>
void ntdll_strcspn(Marshaler& m) {
    Mem g(m);
    const GuestAddr s = arg_z(m, 0), set = arg_z(m, 1);
    u64 i = 0;
    for (;; ++i) {
        const u32 c = g.rc(s + i * cu(wide), wide);
        if (c == 0 || in_set<wide>(g, set, c)) break;
    }
    ret_ptr(m, i);
}

template <bool wide>
void ntdll_strpbrk(Marshaler& m) {
    Mem g(m);
    const GuestAddr s = arg_z(m, 0), set = arg_z(m, 1);
    for (u64 i = 0;; ++i) {
        const u32 c = g.rc(s + i * cu(wide), wide);
        if (c == 0) return ret_ptr(m, 0);
        if (in_set<wide>(g, set, c)) return ret_ptr(m, s + i * cu(wide));
    }
}

// Case-insensitive compares: ASCII folding to lower case. x86 narrow
// returns -1/1, everything else the difference of the folded units.
template <bool wide>
void icmp(Marshaler& m, bool bounded, bool is64) {
    Mem g(m);
    const GuestAddr a = arg_z(m, 0), s = arg_z(m, 1);
    const u64 n = bounded ? arg_z(m, 2) : ~u64{0};
    for (u64 i = 0; i < n; ++i) {
        const u32 x = ascii_lower(g.rc(a + i * cu(wide), wide));
        const u32 y = ascii_lower(g.rc(s + i * cu(wide), wide));
        if (x != y || x == 0) {
            if (x == y) break;
            if (!wide && !is64) return ret_int(m, x < y ? 0xFFFFFFFFu : 1u);
            return ret_int(m, static_cast<u32>(static_cast<i32>(x) - static_cast<i32>(y)));
        }
    }
    ret_int(m, 0);
}

template <bool wide>
void ntdll__stricmp(Marshaler& m, StringExportCtx& cx) {
    icmp<wide>(m, false, cx.is64);
}

void ntdll__strcmpi(Marshaler& m, StringExportCtx& cx) {
    icmp<false>(m, false, cx.is64);
}

template <bool wide>
void ntdll__strnicmp(Marshaler& m, StringExportCtx& cx) {
    icmp<wide>(m, true, cx.is64);
}

template <bool wide, bool upper>
void ntdll__strlwr(Marshaler& m) {
    Mem g(m);
    const GuestAddr s = arg_z(m, 0);
    for (u64 i = 0;; ++i) {
        const u32 c = g.rc(s + i * cu(wide), wide);
        if (c == 0) break;
        const u32 r = upper ? ascii_upper(c)
                            : ascii_lower(c);
        if (r != c) g.wc(s + i * cu(wide), wide, r);
    }
    ret_ptr(m, s);
}

template <bool wide, bool upper>
void ntdll__strlwr_s(Marshaler& m) {
    Mem g(m);
    ret_int(m, case_s(g, wide, arg_z(m, 0), arg_z(m, 1), upper));
}

template <bool wide>
void ntdll__strset_s(Marshaler& m) {
    Mem g(m);
    ret_int(m, set_s(g, wide, arg_z(m, 0), arg_z(m, 1),
                     wide ? static_cast<u16>(m.arg(2)) : static_cast<u8>(m.arg(2))));
}

template <bool wide>
void ntdll__strnset_s(Marshaler& m) {
    Mem g(m);
    ret_int(m, nset_s(g, wide, arg_z(m, 0), arg_z(m, 1),
                      wide ? static_cast<u16>(m.arg(2)) : static_cast<u8>(m.arg(2)),
                      arg_z(m, 3)));
}

template <bool wide>
void ntdll_strcpy_s(Marshaler& m) {
    Mem g(m);
    ret_int(m, copy_s(g, wide, arg_z(m, 0), arg_z(m, 1), arg_z(m, 2)));
}

template <bool wide>
void ntdll_strcat_s(Marshaler& m) {
    Mem g(m);
    ret_int(m, cat_s(g, wide, arg_z(m, 0), arg_z(m, 1), arg_z(m, 2)));
}

template <bool wide>
void ntdll_strncpy_s(Marshaler& m) {
    Mem g(m);
    ret_int(m, ncopy_s(g, wide, arg_z(m, 0), arg_z(m, 1), arg_z(m, 2), arg_z(m, 3)));
}

template <bool wide>
void ntdll_strncat_s(Marshaler& m) {
    Mem g(m);
    ret_int(m, ncat_s(g, wide, arg_z(m, 0), arg_z(m, 1), arg_z(m, 2), arg_z(m, 3)));
}

// strtok_s(str, delims, context): the context is read only when str is
// NULL and written on every call; delims and context are not checked.
template <bool wide>
void ntdll_strtok_s(Marshaler& m) {
    Mem g(m);
    GuestAddr s = arg_z(m, 0);
    const GuestAddr delims = arg_z(m, 1), ctx = arg_z(m, 2);
    // Measured: a NULL context or delimiter set, or no string and a
    // NULL *context, return NULL and write nothing.
    if (ctx == 0 || delims == 0) return ret_ptr(m, 0);
    if (s == 0) s = g.rptr(ctx);
    if (s == 0) return ret_ptr(m, 0);
    while (true) {
        const u32 c = g.rc(s, wide);
        if (c == 0 || !in_set<wide>(g, delims, c)) break;
        s += cu(wide);
    }
    if (g.rc(s, wide) == 0) {
        g.wptr(ctx, s);
        return ret_ptr(m, 0);
    }
    const GuestAddr token = s;
    while (true) {
        const u32 c = g.rc(s, wide);
        if (c == 0) break;
        if (in_set<wide>(g, delims, c)) {
            g.wc(s, wide, 0);
            s += cu(wide);
            break;
        }
        s += cu(wide);
    }
    g.wptr(ctx, s);
    ret_ptr(m, token);
}

template <u16 mask>
void ntdll_isctype(Marshaler& m) {
    ret_int(m, ctype_mask(static_cast<u8>(m.arg(0))) & mask);
}

void ntdll_tolower(Marshaler& m) {
    const u32 c = static_cast<u32>(m.arg(0));
    const u8 low = static_cast<u8>(c);
    ret_int(m, (low >= 'A' && low <= 'Z') ? c + 0x20 : c);
}

void ntdll_toupper(Marshaler& m) {
    ret_int(m, upper_char_acp(static_cast<u8>(m.arg(0))));
}

void ntdll___isascii(Marshaler& m) {
    ret_int(m, static_cast<u32>(m.arg(0)) < 0x80 ? 1 : 0);
}

void ntdll___toascii(Marshaler& m) {
    ret_int(m, static_cast<u32>(m.arg(0)) & 0x7F);
}

void ntdll___iscsym(Marshaler& m) {
    const u8 c = static_cast<u8>(m.arg(0));
    ret_int(m, ((ctype_mask(c) & 0x107) != 0 || c == '_') ? 1 : 0);
}

void ntdll___iscsymf(Marshaler& m) {
    const u8 c = static_cast<u8>(m.arg(0));
    ret_int(m, ((ctype_mask(c) & 0x103) != 0 || c == '_') ? 1 : 0);
}

template <u16 mask>
void ntdll_iswctype_mask(Marshaler& m) {
    ret_int(m, wctype_mask(static_cast<u16>(m.arg(0))) & mask);
}

void ntdll_iswascii(Marshaler& m) {
    ret_int(m, static_cast<u16>(m.arg(0)) < 0x80 ? 1 : 0);
}

void ntdll_iswctype(Marshaler& m) {
    ret_int(m, wctype_mask(static_cast<u16>(m.arg(0))) & static_cast<u16>(m.arg(1)));
}

void ntdll_towlower(Marshaler& m) {
    ret_int(m, downcase_latin1(static_cast<u16>(m.arg(0))));
}

void ntdll_towupper(Marshaler& m) {
    ret_int(m, rtl_upcase(static_cast<u16>(m.arg(0))));
}

void ntdll_abs(Marshaler& m) {
    const i32 v = static_cast<i32>(m.arg(0));
    ret_int(m, v < 0 ? ~static_cast<u32>(v) + 1 : static_cast<u32>(v));
}

void ntdll_labs(Marshaler& m) {
    const i32 v = static_cast<i32>(m.arg(0));
    ret_int(m, v < 0 ? ~static_cast<u32>(v) + 1 : static_cast<u32>(v));
}

template <bool wide>
void ntdll_atoi(Marshaler& m) {
    Mem g(m); ret_int(m, atoi_wrap(g, wide, arg_z(m, 0)));
}

template <bool wide>
void ntdll_atol(Marshaler& m) {
    Mem g(m); ret_int(m, atoi_wrap(g, wide, arg_z(m, 0)));
}

template <bool wide>
void ntdll__atoi64(Marshaler& m) {
    Mem g(m);
    bool overflow = false;
    m.set_return_i64(parse_integer(g, wide, arg_z(m, 0), 0, 10, false, 64, true, overflow));
}

template <bool wide>
void ntdll_strtol(Marshaler& m) {
    Mem g(m);
    bool overflow = false;
    ret_int(m, static_cast<u32>(parse_integer(g, wide, arg_z(m, 0), arg_z(m, 1),
                                              static_cast<i32>(m.arg(2)), false, 32, true, overflow)));
}

template <bool wide>
void ntdll_strtoul(Marshaler& m) {
    Mem g(m);
    bool overflow = false;
    ret_int(m, static_cast<u32>(parse_integer(g, wide, arg_z(m, 0), arg_z(m, 1),
                                              static_cast<i32>(m.arg(2)), true, 32, true, overflow)));
}

void ntdll__wcstoi64(Marshaler& m) {
    Mem g(m);
    bool overflow = false;
    m.set_return_i64(parse_integer(g, true, arg_z(m, 0), arg_z(m, 1),
                                   static_cast<i32>(m.arg(2)), false, 64, true, overflow));
}

void ntdll__wcstoui64(Marshaler& m) {
    Mem g(m);
    bool overflow = false;
    m.set_return_i64(parse_integer(g, true, arg_z(m, 0), arg_z(m, 1),
                                   static_cast<i32>(m.arg(2)), true, 64, true, overflow));
}

struct XtoaKind { bool wide; bool is64; bool is_signed_long; bool is_unsigned; };

// xtoa: _itoa(value, buffer, radix) and friends. A radix of 0 divides by
// zero (measured STATUS_INTEGER_DIVIDE_BY_ZERO); other bad radixes are
// not checked by the plain forms (the digit loop runs as written).
template <XtoaKind x>
void ntdll_xtoa(Marshaler& m) {
    Mem g(m);
    usize i = 0;
    const u64 raw = x.is64 ? arg_q(m, i) : static_cast<u32>(m.arg(i++));
    const GuestAddr buf = arg_z(m, i);
    const u32 radix = static_cast<u32>(m.arg(i + 1));
    if (radix == 0) {
        if (m.has_cpu()) {
            auto& pr = m.cpu()->pending_raise;
            pr.active = true;
            pr.from_helper = false;
            pr.code = 0xC0000094u;  // STATUS_INTEGER_DIVIDE_BY_ZERO
            pr.flags = 0;
            pr.num_args = 0;
        }
        return;
    }
    const u64 value = x.is64 ? raw : raw & 0xFFFFFFFFull;
    const bool neg = !x.is_unsigned && radix == 10 &&
                     (x.is64 ? static_cast<i64>(value) < 0 : static_cast<i32>(value) < 0);
    u64 magnitude = value;
    if (!x.is64 && neg) magnitude = static_cast<u64>(-static_cast<i64>(static_cast<i32>(value)));
    else if (neg) magnitude = ~value + 1;
    // The digits go straight into the buffer, least significant first,
    // then are reversed: radix 1 never ends and runs off the buffer
    // (measured: an access violation), as on Windows.
    u64 pos = 0;
    if (neg) { g.wc(buf, x.wide, '-'); pos = 1; }
    const u64 first = pos;
    do {
        const u32 d = static_cast<u32>(magnitude % radix);
        magnitude /= radix;
        g.wc(buf + pos * cu(x.wide), x.wide, d > 9 ? d - 10 + 'a' : d + '0');
        ++pos;
    } while (magnitude != 0 && !Mem::faulted());
    g.wc(buf + pos * cu(x.wide), x.wide, 0);
    for (u64 lo = first, hi = pos - 1; lo < hi && !Mem::faulted(); ++lo, --hi) {
        const u32 a = g.rc(buf + lo * cu(x.wide), x.wide);
        const u32 c = g.rc(buf + hi * cu(x.wide), x.wide);
        g.wc(buf + lo * cu(x.wide), x.wide, c);
        g.wc(buf + hi * cu(x.wide), x.wide, a);
    }
    ret_ptr(m, buf);
}

struct XtoaSKind { bool wide; bool is64; bool is_unsigned; };

template <XtoaSKind x>
void ntdll_xtoa_s(Marshaler& m) {
    Mem g(m);
    usize i = 0;
    const u64 raw = x.is64 ? arg_q(m, i) : static_cast<u32>(m.arg(i++));
    const GuestAddr buf = arg_z(m, i);
    const u64 size = arg_z(m, i + 1);
    const u32 radix = static_cast<u32>(m.arg(i + 2));
    if (buf == 0 || size == 0) return ret_int(m, kEINVAL);
    g.wc(buf, x.wide, 0);
    if (radix < 2 || radix > 36) return ret_int(m, kEINVAL);
    const u64 value = x.is64 ? raw : raw & 0xFFFFFFFFull;
    const bool neg = !x.is_unsigned && radix == 10 &&
                     (x.is64 ? static_cast<i64>(value) < 0 : static_cast<i32>(value) < 0);
    if (size <= (neg ? 1u : 0u)) return ret_int(m, kERANGE);
    u64 magnitude = value;
    if (neg) magnitude = x.is64 ? ~value + 1 : static_cast<u64>(-static_cast<i64>(static_cast<i32>(value)));
    // Digits are stored least significant first, then reversed; on
    // overflow the buffer keeps what was stored and buf[0] = 0.
    u64 pos = 0;
    if (neg) { g.wc(buf, x.wide, '-'); pos = 1; }
    const u64 first = pos;
    do {
        const u32 d = static_cast<u32>(magnitude % radix);
        magnitude /= radix;
        g.wc(buf + pos * cu(x.wide), x.wide, d > 9 ? d - 10 + 'a' : d + '0');
        ++pos;
    } while (magnitude != 0 && pos < size);
    if (pos >= size) {
        g.wc(buf, x.wide, 0);
        return ret_int(m, kERANGE);
    }
    g.wc(buf + pos * cu(x.wide), x.wide, 0);
    for (u64 lo = first, hi = pos - 1; lo < hi; ++lo, --hi) {
        const u32 a = g.rc(buf + lo * cu(x.wide), x.wide);
        const u32 c = g.rc(buf + hi * cu(x.wide), x.wide);
        g.wc(buf + lo * cu(x.wide), x.wide, c);
        g.wc(buf + hi * cu(x.wide), x.wide, a);
    }
    ret_int(m, 0);
}

// mbstowcs(dst, src, count): RtlMultiByteToUnicodeN over strlen(src)+1
// bytes into count units; the result excludes a converted terminator.
// dst NULL: the unit count of strlen(src) bytes (count ignored).
void ntdll_mbstowcs(Marshaler& m) {
    Mem g(m);
    const GuestAddr dst = arg_z(m, 0), src = arg_z(m, 1);
    const u64 count = arg_z(m, 2);
    std::vector<u8> bytes;
    for (u64 i = 0;; ++i) {
        const u8 c = g.r8(src + i);
        bytes.push_back(c);
        if (c == 0) break;
    }
    std::vector<u16> units(bytes.size() * 2 + 2);
    const auto r = codepage::multi_byte_to_wide(codepage::kCpAcp, 0, bytes.data(), bytes.size(),
                                          units.data(), units.size());
    const usize n = r.ok() ? r.count : 0;
    if (dst == 0) return ret_ptr(m, n > 0 ? n - 1 : 0);
    const usize stored = std::min<u64>(count, n);
    for (usize i = 0; i < stored; ++i) g.w16(dst + 2 * i, units[i]);
    ret_ptr(m, (stored > 0 && units[stored - 1] == 0) ? stored - 1 : stored);
}

// wcstombs(dst, src, count): RtlUnicodeToMultiByteN over wcslen(src)+1
// units into count bytes; the result is the bytes stored minus one,
// whether or not the terminator was among them (measured: count 0 ->
// (size_t)-1). dst NULL: the byte count of wcslen(src) units.
void ntdll_wcstombs(Marshaler& m) {
    Mem g(m);
    const GuestAddr dst = arg_z(m, 0), src = arg_z(m, 1);
    const u64 count = arg_z(m, 2);
    std::vector<u16> units = g.str(src, true);
    units.push_back(0);
    std::vector<u8> out;
    for (const u16 u : units) {
        u8 tmp[8] = {};
        const auto r = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, &u, 1, tmp, sizeof tmp, nullptr, false);
        const u32 nbytes = r.ok() ? r.count : 0;
        for (u32 k = 0; k < nbytes; ++k) out.push_back(tmp[k]);
    }
    if (dst == 0) return ret_ptr(m, out.size() - 1);
    const usize stored = std::min<u64>(count, out.size());
    for (usize i = 0; i < stored; ++i) g.w8(dst + i, out[i]);
    ret_ptr(m, static_cast<u64>(stored) - 1);
}

// _splitpath(path, drive, dir, fname, ext) (narrow only): unbounded.
// _splitpath_s / _wsplitpath_s: each component either NULL with a size
// of 0, or a buffer of the given size; any too small one fails ERANGE
// and every non-NULL buffer is reset (UCRT template, no errno).
void ntdll__splitpath(Marshaler& m) {
    Mem g(m);
    // Measured: a NULL path gives four empty components.
    const GuestAddr path = arg_z(m, 0);
    const std::vector<u16> p = path ? g.str(path, false) : std::vector<u16>{};
    const PathParts r = split_path(p);
    const usize bounds[4][2] = {{0, r.drive_len}, {r.drive_len, r.dir_end},
                                {r.dir_end, r.fname_end}, {r.fname_end, r.total}};
    for (int k = 0; k < 4; ++k) {
        const GuestAddr out = arg_z(m, 1 + k);
        if (out == 0) continue;
        usize n = 0;
        for (usize i = bounds[k][0]; i < bounds[k][1]; ++i) g.w8(out + n++, static_cast<u8>(p[i]));
        g.w8(out + n, 0);
    }
}

template <bool wide>
void ntdll__splitpath_s(Marshaler& m) {
    Mem g(m);
    const GuestAddr path = arg_z(m, 0);
    GuestAddr out[4];
    u64 size[4];
    for (int k = 0; k < 4; ++k) {
        out[k] = arg_z(m, 1 + 2 * k);
        size[k] = arg_z(m, 2 + 2 * k);
    }
    auto reset_all = [&] {
        for (int k = 0; k < 4; ++k) if (out[k] != 0 && size[k] != 0) g.wc(out[k], wide, 0);
    };
    if (path == 0) { reset_all(); return ret_int(m, kEINVAL); }
    for (int k = 0; k < 4; ++k) {
        if ((out[k] == 0) != (size[k] == 0)) { reset_all(); return ret_int(m, kEINVAL); }
    }
    const std::vector<u16> p = g.str(path, wide);
    const PathParts r = split_path(p);
    const usize bounds[4][2] = {{0, r.drive_len}, {r.drive_len, r.dir_end},
                                {r.dir_end, r.fname_end}, {r.fname_end, r.total}};
    for (int k = 0; k < 4; ++k) {
        if (out[k] == 0) continue;
        const usize n = bounds[k][1] - bounds[k][0];
        if (size[k] <= n) { reset_all(); return ret_int(m, kERANGE); }
        for (usize i = 0; i < n; ++i) g.wc(out[k] + i * cu(wide), wide, p[bounds[k][0] + i]);
        g.wc(out[k] + n * cu(wide), wide, 0);
    }
    ret_int(m, 0);
}

// _makepath_s(dst, size, drive, dir, fname, ext).
template <bool wide>
void ntdll__makepath_s(Marshaler& m) {
    Mem g(m);
    const GuestAddr dst = arg_z(m, 0);
    const u64 size = arg_z(m, 1);
    if (dst == 0 || size == 0) return ret_int(m, kEINVAL);
    std::vector<u16> out;
    auto append = [&](GuestAddr s) {
        if (s == 0) return std::vector<u16>{};
        return g.str(s, wide);
    };
    const GuestAddr drive = arg_z(m, 2), dir = arg_z(m, 3), fname = arg_z(m, 4), ext = arg_z(m, 5);
    u64 written = 0;
    bool overflow = false;
    auto put = [&](u16 c) {
        // Room is kept for the terminator (measured: size 5 stores 4).
        if (overflow || written + 1 >= size) { overflow = true; return; }
        g.wc(dst + written * cu(wide), wide, c);
        ++written;
    };
    const std::vector<u16> dv = append(drive);
    if (!dv.empty()) { put(dv[0]); put(':'); }
    const std::vector<u16> dirv = append(dir);
    for (const u16 c : dirv) put(c);
    if (!dirv.empty() && dirv.back() != '/' && dirv.back() != '\\') put('\\');
    for (const u16 c : append(fname)) put(c);
    const std::vector<u16> ev = append(ext);
    if (!ev.empty() && ev[0] != '.') put('.');
    for (const u16 c : ev) put(c);
    if (overflow || written >= size) { g.wc(dst, wide, 0); return ret_int(m, kERANGE); }
    g.wc(dst + written * cu(wide), wide, 0);
    ret_int(m, 0);
}

// The CRT qsort (median-of-three quicksort with insertion sort below 8
// elements); the comparator order is observable and measured.
void sort(Mem& g, GuestAddr base, u64 num, u64 width,
          const std::function<i32(GuestAddr, GuestAddr)>& cmp) {
    auto swap = [&](GuestAddr a, GuestAddr c) {
        if (a == c) return;
        for (u64 i = 0; i < width; ++i) {
            const u8 x = g.r8(a + i), y = g.r8(c + i);
            g.w8(a + i, y);
            g.w8(c + i, x);
        }
    };
    auto shortsort = [&](GuestAddr lo, GuestAddr hi) {
        while (hi > lo) {
            GuestAddr max = lo;
            for (GuestAddr p = lo + width; p <= hi; p += width) {
                if (cmp(p, max) > 0) max = p;
            }
            swap(max, hi);
            hi -= width;
        }
    };
    if (num < 2) return;
    GuestAddr lostk[64], histk[64];
    int stkptr = 0;
    GuestAddr lo = base, hi = base + width * (num - 1);
    for (;;) {
        const u64 size = (hi - lo) / width + 1;
        if (size <= 8) {
            shortsort(lo, hi);
        } else {
            const GuestAddr mid = lo + (size / 2) * width;
            if (cmp(lo, mid) > 0) swap(lo, mid);
            if (cmp(lo, hi) > 0) swap(lo, hi);
            if (cmp(mid, hi) > 0) swap(mid, hi);
            GuestAddr loguy = lo, higuy = hi, m2 = mid;
            for (;;) {
                if (m2 > loguy) {
                    do { loguy += width; } while (loguy < m2 && cmp(loguy, m2) <= 0);
                }
                if (m2 <= loguy) {
                    do { loguy += width; } while (loguy <= hi && cmp(loguy, m2) <= 0);
                }
                do { higuy -= width; } while (higuy > m2 && cmp(higuy, m2) > 0);
                if (higuy < loguy) break;
                swap(loguy, higuy);
                if (m2 == higuy) m2 = loguy;
            }
            higuy += width;
            if (m2 < higuy) {
                do { higuy -= width; } while (higuy > m2 && cmp(higuy, m2) == 0);
            }
            if (m2 >= higuy) {
                do { higuy -= width; } while (higuy > lo && cmp(higuy, m2) == 0);
            }
            if (higuy - lo >= hi - loguy) {
                if (lo < higuy) { lostk[stkptr] = lo; histk[stkptr] = higuy; ++stkptr; }
                if (loguy < hi) { lo = loguy; continue; }
            } else {
                if (loguy < hi) { lostk[stkptr] = loguy; histk[stkptr] = hi; ++stkptr; }
                if (lo < higuy) { hi = higuy; continue; }
            }
        }
        if (--stkptr >= 0) { lo = lostk[stkptr]; hi = histk[stkptr]; continue; }
        return;
    }
}

void ntdll_qsort(Marshaler& m, StringExportCtx& cx) {
    Mem g(m);
    const GuestAddr base = arg_z(m, 0), cmp = arg_z(m, 3);
    const u64 num = arg_z(m, 1), width = arg_z(m, 2);
    if (width == 0 || cmp == 0 || (base == 0 && num != 0)) return;
    sort(g, base, num, width, [&](GuestAddr a, GuestAddr c) { return cx.call2(cmp, a, c); });
}

void ntdll_qsort_s(Marshaler& m, StringExportCtx& cx) {
    Mem g(m);
    const GuestAddr base = arg_z(m, 0), cmp = arg_z(m, 3), ctx = arg_z(m, 4);
    const u64 num = arg_z(m, 1), width = arg_z(m, 2);
    if (width == 0 || cmp == 0 || (base == 0 && num != 0)) return;
    sort(g, base, num, width, [&](GuestAddr a, GuestAddr c) { return cx.call3(cmp, ctx, a, c); });
}

// bsearch: the CRT's halving loop (lo + (num/2)*width; odd/even split).
GuestAddr search(u64 key, GuestAddr base, u64 num, u64 width,
                 const std::function<i32(u64, GuestAddr)>& cmp) {
    GuestAddr lo = base, hi = base + (num - 1) * width;
    while (lo <= hi) {
        const u64 half = num / 2;
        if (half != 0) {
            const GuestAddr mid = lo + (num & 1 ? half : half - 1) * width;
            const i32 r = cmp(key, mid);
            if (r == 0) return mid;
            if (r < 0) {
                hi = mid - width;
                num = num & 1 ? half : half - 1;
            } else {
                lo = mid + width;
                num = half;
            }
        } else if (num != 0) {
            return cmp(key, lo) ? 0 : lo;
        } else {
            break;
        }
    }
    return 0;
}

void ntdll_bsearch(Marshaler& m, StringExportCtx& cx) {
    const u64 key = arg_z(m, 0);
    const GuestAddr base = arg_z(m, 1), cmp = arg_z(m, 4);
    const u64 num = arg_z(m, 2), width = arg_z(m, 3);
    if (width == 0 || cmp == 0 || (base == 0 && num != 0) || num == 0) return ret_ptr(m, 0);
    ret_ptr(m, search(key, base, num, width, [&](u64 k, GuestAddr e) { return cx.call2(cmp, k, e); }));
}

void ntdll_bsearch_s(Marshaler& m, StringExportCtx& cx) {
    const u64 key = arg_z(m, 0);
    const GuestAddr base = arg_z(m, 1), cmp = arg_z(m, 4), ctx = arg_z(m, 5);
    const u64 num = arg_z(m, 2), width = arg_z(m, 3);
    if (width == 0 || cmp == 0 || (base == 0 && num != 0) || num == 0) return ret_ptr(m, 0);
    ret_ptr(m, search(key, base, num, width, [&](u64 k, GuestAddr e) { return cx.call3(cmp, ctx, k, e); }));
}

void ntdll__lfind(Marshaler& m, StringExportCtx& cx) {
    Mem g(m);
    const u64 key = arg_z(m, 0);
    const GuestAddr base = arg_z(m, 1), pnum = arg_z(m, 2), cmp = arg_z(m, 4);
    const u64 width = static_cast<u32>(m.arg(3));
    if (pnum == 0 || cmp == 0) return ret_ptr(m, 0);
    const u32 num = g.r32(pnum);
    if (base == 0 && num != 0) return ret_ptr(m, 0);
    for (u32 i = 0; i < num; ++i) {
        if (cx.call2(cmp, key, base + i * width) == 0) return ret_ptr(m, base + i * width);
    }
    ret_ptr(m, 0);
}

/// Every string export, in the order add_string_exports registered them.
constexpr ExportRow<StringExportCtx> kStringExports[] = {
    row<StringExportCtx, guarded_export<ntdll__errno>>("_errno", 0, 0),
    // memory: the host bodies shared with msvcrt (unguarded)
    row<StringExportCtx, ntdll_vcrt_body<vcrt::Fn::Memchr>>("memchr", 0, 0),
    row<StringExportCtx, ntdll_vcrt_body<vcrt::Fn::Memcmp>>("memcmp", 0, 0),
    row<StringExportCtx, ntdll_vcrt_body<vcrt::Fn::Memcpy>>("memcpy", 0, 0),
    row<StringExportCtx, ntdll_vcrt_body<vcrt::Fn::Memmove>>("memmove", 0, 0),
    row<StringExportCtx, ntdll_vcrt_body<vcrt::Fn::Memset>>("memset", 0, 0),
    row<StringExportCtx, ntdll_vcrt_body<vcrt::Fn::Strchr>>("strchr", 0, 0),
    row<StringExportCtx, ntdll_vcrt_body<vcrt::Fn::Strrchr>>("strrchr", 0, 0),
    row<StringExportCtx, ntdll_vcrt_body<vcrt::Fn::Strstr>>("strstr", 0, 0),
    row<StringExportCtx, ntdll_vcrt_body<vcrt::Fn::Wcschr>>("wcschr", 0, 0),
    row<StringExportCtx, ntdll_vcrt_body<vcrt::Fn::Wcsrchr>>("wcsrchr", 0, 0),
    row<StringExportCtx, ntdll_vcrt_body<vcrt::Fn::Wcsstr>>("wcsstr", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_memcpy_s>>("memcpy_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_memmove_s>>("memmove_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__memccpy>>("_memccpy", 0, 0),
    row<StringExportCtx, guarded_export_ctx<ntdll__memicmp>>("_memicmp", 0, 0),
    // strings, narrow and wide (the old loop: narrow, then wide)
    row<StringExportCtx, guarded_export<ntdll_strlen<false>>>("strlen", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strnlen<false>>>("strnlen", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcpy<false>>>("strcpy", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcat<false>>>("strcat", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strncpy<false>>>("strncpy", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strncat<false>>>("strncat", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcmp<false>>>("strcmp", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strncmp<false>>>("strncmp", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strspn<false>>>("strspn", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcspn<false>>>("strcspn", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strpbrk<false>>>("strpbrk", 0, 0),
    row<StringExportCtx, guarded_export_ctx<ntdll__stricmp<false>>>("_stricmp", 0, 0),
    row<StringExportCtx, guarded_export_ctx<ntdll__strcmpi>>("_strcmpi", 0, 0),
    row<StringExportCtx, guarded_export_ctx<ntdll__strnicmp<false>>>("_strnicmp", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strlwr<false, false>>>("_strlwr", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strlwr_s<false, false>>>("_strlwr_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strlwr<false, true>>>("_strupr", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strlwr_s<false, true>>>("_strupr_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strset_s<false>>>("_strset_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strnset_s<false>>>("_strnset_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcpy_s<false>>>("strcpy_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcat_s<false>>>("strcat_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strncpy_s<false>>>("strncpy_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strncat_s<false>>>("strncat_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strtok_s<false>>>("strtok_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strlen<true>>>("wcslen", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strnlen<true>>>("wcsnlen", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcpy<true>>>("wcscpy", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcat<true>>>("wcscat", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strncpy<true>>>("wcsncpy", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strncat<true>>>("wcsncat", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcmp<true>>>("wcscmp", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strncmp<true>>>("wcsncmp", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strspn<true>>>("wcsspn", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcspn<true>>>("wcscspn", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strpbrk<true>>>("wcspbrk", 0, 0),
    row<StringExportCtx, guarded_export_ctx<ntdll__stricmp<true>>>("_wcsicmp", 0, 0),
    row<StringExportCtx, guarded_export_ctx<ntdll__strnicmp<true>>>("_wcsnicmp", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strlwr<true, false>>>("_wcslwr", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strlwr_s<true, false>>>("_wcslwr_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strlwr<true, true>>>("_wcsupr", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strlwr_s<true, true>>>("_wcsupr_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strset_s<true>>>("_wcsset_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__strnset_s<true>>>("_wcsnset_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcpy_s<true>>>("wcscpy_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strcat_s<true>>>("wcscat_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strncpy_s<true>>>("wcsncpy_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strncat_s<true>>>("wcsncat_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strtok_s<true>>>("wcstok_s", 0, 0),
    // ctype
    row<StringExportCtx, guarded_export<ntdll_isctype<0x107>>>("isalnum", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_isctype<0x103>>>("isalpha", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_isctype<0x20>>>("iscntrl", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_isctype<0x04>>>("isdigit", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_isctype<0x117>>>("isgraph", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_isctype<0x02>>>("islower", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_isctype<0x157>>>("isprint", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_isctype<0x10>>>("ispunct", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_isctype<0x08>>>("isspace", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_isctype<0x01>>>("isupper", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_isctype<0x80>>>("isxdigit", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_tolower>>("tolower", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_toupper>>("toupper", 0, 0),
    row<StringExportCtx, guarded_export<ntdll___isascii>>("__isascii", 0, 0),
    row<StringExportCtx, guarded_export<ntdll___toascii>>("__toascii", 0, 0),
    row<StringExportCtx, guarded_export<ntdll___iscsym>>("__iscsym", 0, 0),
    row<StringExportCtx, guarded_export<ntdll___iscsymf>>("__iscsymf", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_iswctype_mask<0x107>>>("iswalnum", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_iswctype_mask<0x103>>>("iswalpha", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_iswctype_mask<0x04>>>("iswdigit", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_iswctype_mask<0x117>>>("iswgraph", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_iswctype_mask<0x02>>>("iswlower", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_iswctype_mask<0x157>>>("iswprint", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_iswctype_mask<0x08>>>("iswspace", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_iswctype_mask<0x80>>>("iswxdigit", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_iswascii>>("iswascii", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_iswctype>>("iswctype", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_towlower>>("towlower", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_towupper>>("towupper", 0, 0),
    // integer conversions
    row<StringExportCtx, guarded_export<ntdll_abs>>("abs", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_labs>>("labs", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_atoi<false>>>("atoi", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_atol<false>>>("atol", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__atoi64<false>>>("_atoi64", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strtol<false>>>("strtol", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strtoul<false>>>("strtoul", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_atoi<true>>>("_wtoi", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_atol<true>>>("_wtol", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__atoi64<true>>>("_wtoi64", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strtol<true>>>("wcstol", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_strtoul<true>>>("wcstoul", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__wcstoi64>>("_wcstoi64", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__wcstoui64>>("_wcstoui64", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa<XtoaKind{false, false, true, false}>>>("_itoa", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa<XtoaKind{false, false, true, false}>>>("_ltoa", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa<XtoaKind{false, false, false, true}>>>("_ultoa", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa<XtoaKind{true, false, true, false}>>>("_itow", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa<XtoaKind{true, false, true, false}>>>("_ltow", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa<XtoaKind{true, false, false, true}>>>("_ultow", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa<XtoaKind{false, true, true, false}>>>("_i64toa", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa<XtoaKind{false, true, false, true}>>>("_ui64toa", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa<XtoaKind{true, true, true, false}>>>("_i64tow", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa<XtoaKind{true, true, false, true}>>>("_ui64tow", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa_s<XtoaSKind{false, false, false}>>>("_itoa_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa_s<XtoaSKind{false, false, false}>>>("_ltoa_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa_s<XtoaSKind{false, false, true}>>>("_ultoa_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa_s<XtoaSKind{true, false, false}>>>("_itow_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa_s<XtoaSKind{true, false, false}>>>("_ltow_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa_s<XtoaSKind{true, false, true}>>>("_ultow_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa_s<XtoaSKind{false, true, false}>>>("_i64toa_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa_s<XtoaSKind{false, true, true}>>>("_ui64toa_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa_s<XtoaSKind{true, true, false}>>>("_i64tow_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_xtoa_s<XtoaSKind{true, true, true}>>>("_ui64tow_s", 0, 0),
    // multibyte conversion through the ANSI code page
    row<StringExportCtx, guarded_export<ntdll_mbstowcs>>("mbstowcs", 0, 0),
    row<StringExportCtx, guarded_export<ntdll_wcstombs>>("wcstombs", 0, 0),
    // path splitting and joining (the old loop: narrow, then wide)
    row<StringExportCtx, guarded_export<ntdll__splitpath>>("_splitpath", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__splitpath_s<false>>>("_splitpath_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__makepath_s<false>>>("_makepath_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__splitpath_s<true>>>("_wsplitpath_s", 0, 0),
    row<StringExportCtx, guarded_export<ntdll__makepath_s<true>>>("_wmakepath_s", 0, 0),
    // search and sort
    row<StringExportCtx, guarded_export_ctx<ntdll_qsort>>("qsort", 0, 0),
    row<StringExportCtx, guarded_export_ctx<ntdll_qsort_s>>("qsort_s", 0, 0),
    row<StringExportCtx, guarded_export_ctx<ntdll_bsearch>>("bsearch", 0, 0),
    row<StringExportCtx, guarded_export_ctx<ntdll_bsearch_s>>("bsearch_s", 0, 0),
    row<StringExportCtx, guarded_export_ctx<ntdll__lfind>>("_lfind", 0, 0),
};

}  // namespace

void add_string_exports(DllExports& exports, bool is64, const Services& services) {
    append_rows(exports, kStringExports,
                std::make_shared<StringExportCtx>(StringExportCtx{is64, services.call_guest}));
}

}  // namespace detail

void add_ntdll_crt_exports(DllExports& exports, bool guest_is_64bit, Services services) {
    detail::add_string_exports(exports, guest_is_64bit, services);
    detail::add_format_exports(exports, guest_is_64bit);
    detail::add_math_exports(exports, guest_is_64bit);
}

}  // namespace vitreo::winapi::ntdll_crt
