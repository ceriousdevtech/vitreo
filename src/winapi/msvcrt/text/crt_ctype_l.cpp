// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_ctype_l.cpp
/// @brief C-locale `_l` character functions, _free_locale, __lconv_init,
///        _mbsicmp / _mbsnicmp / _mbsnbicmp / _mbslen and _ltow.
///
/// Vitreo's CRT runs only the "C" locale: _create_locale hands out one token
/// (crt_string_locale_registration.cpp) and every `_l` function behaves as the
/// C locale for NULL or that token. Measured contract (crt_m1c_probe.c "r"
/// rows, msvcrt.dll and ucrtbase.dll, x86 and x64 unless noted):
///
///  * _isctype_l(c, mask, loc): c in -1..255 indexes the C-locale _ctype table
///    (EOF classifies as nothing). Any other c is not an index: its low byte
///    goes through the ANSI code page and GetStringTypeA(CT_CTYPE1), and that
///    type is masked (Vitreo has no lead bytes, so the high byte never pairs).
///  * _toupper_l / _tolower_l: C-locale table for 0..255 (ASCII letters only);
///    any other c maps its low byte through the ANSI code page with
///    LCMapString case rules and returns that byte. ucrtbase returns EOF
///    unchanged; msvcrt.dll treats -1 like any other out-of-range value.
///  * _toupper / _tolower are unconditional `c - 'a' + 'A'` / `c - 'A' + 'a'`.
///  * _towupper_l / _towlower_l: ASCII letters only (C locale).
///  * isleadbyte / _isleadbyte_l: 0 (the C locale has no lead bytes).
///  * _free_locale accepts NULL and any _create_locale result; no errno, no
///    handler. __lconv_init returns 0.
///  * _mbsicmp / _mbsnicmp / _mbsnbicmp: NULL with a count > 0 is EINVAL
///    through the handler and _NLSCMPERROR; a zero count returns 0 first.
///    Bytes fold ASCII A-Z only. The result is the difference of the first
///    differing folded bytes, except where the x86 builds return only its
///    sign: msvcrt.dll _mbsicmp, and both DLLs' _mbsnicmp / _mbsnbicmp.
///  * _mbslen counts bytes (single-byte multibyte code page); NULL faults.
///  * _ltow: no validation in either DLL; digits past 'z' continue the
///    alphabet (radix 37 writes 'q' for 26); only radix 10 is signed.

#include "winapi/msvcrt/text/crt_ctype_l.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "vitreo/case_fold.hpp"

#include <cwctype>
#include <locale.h>
#include <xlocale.h>

namespace vitreo::winapi::inline msvcrt {

namespace {

constexpr u32 kEinval = 22;
constexpr u32 kNlsCmpError = 0x7FFFFFFFu;

/// GetStringTypeA(CT_CTYPE1) of one byte in the ANSI code page.
u16 ansi_byte_ctype1(u8 byte) {
    // Measured (crt_m1c_probe, the 0x100..0x1ff _isctype_l row): in code page
    // 1252 GetStringTypeA reports no CT_CTYPE1 type at all for 0x80 (euro),
    // 0x88 (modifier circumflex), 0x98 (small tilde) and 0x99 (trade mark),
    // where the Unicode classification of the same characters is non-zero.
    if (codepage::ansi_code_page() == 1252 &&
        (byte == 0x80 || byte == 0x88 || byte == 0x98 || byte == 0x99)) {
        return 0;
    }
    u16 wide = 0;
    const auto r = codepage::multi_byte_to_wide(codepage::kCpAcp, 0, &byte, 1, &wide, 1);
    if (!r.ok() || r.count != 1) return 0;
    return codepage::ctype1_flags(wide);
}

/// LCMapStringA(LCMAP_UPPERCASE / LCMAP_LOWERCASE) of one byte in the ANSI
/// code page; a mapping with no single-byte form leaves the byte alone.
u8 ansi_byte_case(u8 byte, bool upper) {
    static locale_t unicode = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", (locale_t)0);
    u16 wide = 0;
    const auto in = codepage::multi_byte_to_wide(codepage::kCpAcp, 0, &byte, 1, &wide, 1);
    if (!in.ok() || in.count != 1 || unicode == (locale_t)0) return byte;
    const auto mapped = static_cast<u16>(upper ? towupper_l(wide, unicode) : towlower_l(wide, unicode));
    if (mapped == wide) return byte;
    u8 out = 0;
    const auto back = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, &mapped, 1, &out, 1,
                                                   nullptr, true);
    if (!back.ok() || back.count != 1 || back.used_default) return byte;
    return out;
}

void set_errno(CrtMemoryManager& mem, u32 value) { mem.set_errno(value); }

/// Case-insensitive compare of at most `limit` bytes.
void mbs_icompare(Marshaler& m, CrtMemoryManager& mem, u64 limit, bool sign_only) {
    const GuestAddr a = m.arg_ptr(0);
    const GuestAddr b = m.arg_ptr(1);
    if (limit == 0) { m.set_return(0); return; }
    if (a == 0 || b == 0) {
        set_errno(mem, kEinval);
        if (!mem.invalid_parameter()) return;
        m.set_return(kNlsCmpError);
        return;
    }
    for (u64 i = 0; i < limit; ++i) {
        const u8 ca = ascii_lower(m.read_u8(a + i).value_or(0));
        const u8 cb = ascii_lower(m.read_u8(b + i).value_or(0));
        if (ca != cb) {
            const i32 diff = static_cast<i32>(ca) - static_cast<i32>(cb);
            m.set_return(static_cast<u32>(sign_only ? (diff < 0 ? -1 : 1) : diff));
            return;
        }
        if (ca == 0) break;
    }
    m.set_return(0);
}

void raise_fault(Marshaler& m, u32 code, GuestAddr address) {
    if (!m.cpu()) return;
    auto& fault = m.cpu()->pending_raise;
    fault.active = true;
    fault.code = code;
    fault.flags = 0;
    fault.num_args = code == 0xC0000005u ? 2 : 0;
    fault.args[0] = 1;  // write
    fault.args[1] = address;
}

// int _isctype_l(int c, int mask, _locale_t)
void crt_isctype_l(Marshaler& m) {
    const auto c = static_cast<i32>(static_cast<u32>(m.arg(0)));
    const auto mask = static_cast<u32>(m.arg(1)) & 0xFFFFu;
    if (c == -1) { m.set_return(0); return; }
    const u16 bits = (c >= 0 && c <= 255)
        ? CrtDataBlock::ctype_bits(static_cast<u8>(c))
        : ansi_byte_ctype1(static_cast<u8>(c & 0xFF));
    m.set_return(bits & mask);
}

// int isleadbyte(int c) / _isleadbyte_l(int c, _locale_t)
void crt_isleadbyte(Marshaler& m) { m.set_return(0); }

// int _toupper(int c) / _tolower(int c)
void crt_toupper(Marshaler& m) {
    m.set_return(static_cast<u32>(static_cast<i32>(static_cast<u32>(m.arg(0))) - 'a' + 'A'));
}

void crt_tolower(Marshaler& m) {
    m.set_return(static_cast<u32>(static_cast<i32>(static_cast<u32>(m.arg(0))) - 'A' + 'a'));
}

// int _toupper_l(int c, _locale_t) / _tolower_l(int c, _locale_t)
template <bool Upper>
void crt_case_l(Marshaler& m) {
    constexpr bool upper = Upper;
    const auto c = static_cast<i32>(static_cast<u32>(m.arg(0)));
    const bool msvcrt = CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt;
    if (c >= 0 && c <= 255) {
        const auto byte = static_cast<u8>(c);
        if (upper) m.set_return((byte >= 'a' && byte <= 'z') ? byte - 32u : byte);
        else m.set_return((byte >= 'A' && byte <= 'Z') ? byte + 32u : byte);
        return;
    }
    if (c == -1 && !msvcrt) { m.set_return(static_cast<u32>(c)); return; }
    m.set_return(ansi_byte_case(static_cast<u8>(c & 0xFF), upper));
}

// wint_t _towupper_l(wint_t c, _locale_t) / _towlower_l
void crt_towupper_l(Marshaler& m) {
    const auto c = static_cast<u16>(m.arg(0));
    m.set_return((c >= 'a' && c <= 'z') ? c - 32u : c);
}

void crt_towlower_l(Marshaler& m) {
    const auto c = static_cast<u16>(m.arg(0));
    m.set_return((c >= 'A' && c <= 'Z') ? c + 32u : c);
}

// void _free_locale(_locale_t): the C-locale token owns nothing.
void crt_free_locale(Marshaler& m) { (void)m.arg(0); }

// int __lconv_init(void)
void crt_lconv_init(Marshaler& m) { m.set_return(0); }

// int _mbsicmp(const unsigned char*, const unsigned char*)
void crt_mbsicmp(Marshaler& m, CrtMemoryManager& mem_mgr) {
    const bool sign = !m.cpu_is_64bit() &&
        CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt;
    mbs_icompare(m, mem_mgr, ~u64{0}, sign);
}

// int _mbsnicmp(s1, s2, size_t count) / _mbsnbicmp: count characters /
// bytes, the same thing in a single-byte multibyte code page.
void crt_mbsnicmp(Marshaler& m, CrtMemoryManager& mem_mgr) {
    const u64 count = m.cpu_is_64bit() ? m.arg(2) : static_cast<u32>(m.arg(2));
    mbs_icompare(m, mem_mgr, count, !m.cpu_is_64bit());
}

// size_t _mbslen(const unsigned char*)
void crt_mbslen(Marshaler& m) {
    const GuestAddr s = m.arg_ptr(0);
    u64 n = 0;
    while (true) {
        auto byte = m.read_u8(s + n);
        if (byte.is_err()) {
            // Neither DLL validates: a NULL or unreadable string faults.
            if (m.cpu()) {
                auto& fault = m.cpu()->pending_raise;
                fault.active = true; fault.code = 0xC0000005u; fault.flags = 0;
                fault.num_args = 2; fault.args[0] = 0; fault.args[1] = s + n;
            }
            return;
        }
        if (byte.value() == 0) break;
        ++n;
    }
    m.set_return(n);
}

// wchar_t* _ltow(long value, wchar_t* buffer, int radix)
void crt_ltow(Marshaler& m) {
    const u32 value = static_cast<u32>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const auto radix = static_cast<i32>(static_cast<u32>(m.arg(2)));
    if (radix == 0) { raise_fault(m, 0xC0000094u, 0); return; }   // integer divide by zero
    if (radix == 1) {
        // The digit loop never ends and runs off the end of the buffer.
        raise_fault(m, 0xC0000005u, buffer);
        return;
    }
    const bool negative = radix == 10 && static_cast<i32>(value) < 0;
    u32 magnitude = negative ? 0u - value : value;
    const auto r = static_cast<u32>(radix);
    u16 digits[40];
    unsigned count = 0;
    do {
        const u32 d = magnitude % r;
        digits[count++] = static_cast<u16>(d < 10 ? u'0' + d : u'a' + d - 10);
        magnitude /= r;
    } while (magnitude != 0 && count < 40);
    unsigned pos = 0;
    auto put = [&](u16 ch) {
        if (m.write_u16(buffer + 2ull * pos, ch).is_err()) {
            raise_fault(m, 0xC0000005u, buffer + 2ull * pos);
            return false;
        }
        ++pos;
        return true;
    };
    if (negative && !put(u'-')) return;
    while (count > 0) if (!put(digits[--count])) return;
    if (!put(0)) return;
    m.set_return(buffer);
}

constexpr ExportRow<CrtMemoryManager> kCtypeLExports[] = {
    row<CrtMemoryManager, crt_isctype_l>("_isctype_l", 0, 0),
    row<CrtMemoryManager, crt_isleadbyte>("isleadbyte", 0, 0),
    row<CrtMemoryManager, crt_isleadbyte>("_isleadbyte_l", 0, 0),
    row<CrtMemoryManager, crt_toupper>("_toupper", 0, 0),
    row<CrtMemoryManager, crt_tolower>("_tolower", 0, 0),
    row<CrtMemoryManager, crt_case_l<true>>("_toupper_l", 0, 0),
    row<CrtMemoryManager, crt_case_l<false>>("_tolower_l", 0, 0),
    row<CrtMemoryManager, crt_towupper_l>("_towupper_l", 0, 0),
    row<CrtMemoryManager, crt_towlower_l>("_towlower_l", 0, 0),
    row<CrtMemoryManager, crt_free_locale>("_free_locale", 0, 0),
    row<CrtMemoryManager, crt_lconv_init>("__lconv_init", 0, 0),
    row<CrtMemoryManager, crt_mbsicmp>("_mbsicmp", 0, 0),
    row<CrtMemoryManager, crt_mbsnicmp>("_mbsnicmp", 0, 0),
    row<CrtMemoryManager, crt_mbsnicmp>("_mbsnbicmp", 0, 0),
    row<CrtMemoryManager, crt_mbslen>("_mbslen", 0, 0),
    row<CrtMemoryManager, crt_ltow>("_ltow", 0, 0),
};

} // namespace

DllExports create_crt_ctype_l_thunks(CrtMemoryManager& mem_mgr) {
    DllExports exports;

    append_rows(exports, kCtypeLExports, mem_mgr);

    return exports;
}

} // namespace vitreo::winapi::msvcrt
