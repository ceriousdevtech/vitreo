// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_string_classic_registration.cpp
/// @brief The narrow <ctype.h> exports, strstr, _strrev, wcscpy, iswxdigit,
///        wcsncpy, _itoa / _ltoa / _ultoa and wcschr.
///
/// Split out of crt_string_registration.cpp.

#include "winapi/msvcrt/text/crt_string_registration_internal.hpp"
#include "winapi/msvcrt/text/crt_wctype_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>
#include "ipc/hwnd_registry.hpp"
#include <unistd.h>

namespace vitreo::winapi::inline msvcrt {

namespace {

// __isascii classifies the full Windows int, independent of locale.
void crt_isascii(Marshaler& m) {
    const auto character = static_cast<u32>(m.arg(0));
    m.set_return(character <= 0x7Fu ? 1u : 0u);
}

// ---- Pinball.exe: atoi, atol, isdigit, isalnum, isspace, strstr, wcscpy, _itoa, _ltoa ----

// isdigit(int c) -> int
void crt_isdigit(Marshaler& m) {
    int c = static_cast<int>(m.arg(0)) & 0xFF;
    m.set_return(std::isdigit(c) ? 1u : 0u);
}

// The remaining <ctype.h> classifiers. The CRT's classification is
// locale-dependent; Vitreo only publishes the "C" locale, whose tables are
// exactly the host's for the 0..255 range these take.
int crt_ctype_isalpha(int c) { return std::isalpha(c);  }
int crt_ctype_isprint(int c) { return std::isprint(c);  }
int crt_ctype_isgraph(int c) { return std::isgraph(c);  }
int crt_ctype_ispunct(int c) { return std::ispunct(c);  }
int crt_ctype_iscntrl(int c) { return std::iscntrl(c);  }
int crt_ctype_islower(int c) { return std::islower(c);  }
int crt_ctype_isupper(int c) { return std::isupper(c);  }
int crt_ctype_isxdigit(int c) { return std::isxdigit(c); }

template <int (*fn)(int)>
void crt_ctype_classify(Marshaler& m) {
    const int c = static_cast<int>(m.arg(0)) & 0xFF;
    m.set_return(fn(c) ? 1u : 0u);
}

// tolower(int c) -> int
// Learn / C11 7.4.2.1: EOF and values outside 0..UCHAR_MAX are returned
// unchanged (masking with 0xFF made tolower(EOF)==255 and broke
// `tolower(getc(f)) != EOF` loops).
void crt_tolower(Marshaler& m) {
    const int c = static_cast<int>(m.arg(0));
    if (c < 0 || c > 255) {
        m.set_return(static_cast<u64>(static_cast<u32>(c)));
        return;
    }
    m.set_return(static_cast<u32>(
        std::tolower(static_cast<unsigned char>(c))));
}

// isalnum(int c) -> int
void crt_isalnum(Marshaler& m) {
    int c = static_cast<int>(m.arg(0)) & 0xFF;
    m.set_return(std::isalnum(c) ? 1u : 0u);
}

// isspace(int c) -> int
// int isblank(int c) (UCRT). Measured in the "C" locale (ucrt_gimp_probe
// "isblank"): '\t' and ' ' return _BLANK (0x40), EOF and every other byte
// 0 -- the "C" ctype table's _BLANK bit, plus tab.
void crt_isblank(Marshaler& m) {
    const auto c = static_cast<i32>(static_cast<u32>(m.arg(0)));
    if (c == '\t') {
        m.set_return(0x40u);
        return;
    }
    if (c < 0 || c > 255) {
        m.set_return(0u);
        return;
    }
    m.set_return(CrtDataBlock::ctype_bits(static_cast<u8>(c)) & 0x40u);
}

void crt_isspace(Marshaler& m) {
    int c = static_cast<int>(m.arg(0)) & 0xFF;
    m.set_return(std::isspace(c) ? 1u : 0u);
}

// toupper(int c) -> int
// Same contract as tolower: EOF and values outside 0..UCHAR_MAX unchanged.
void crt_toupper(Marshaler& m) {
    const int c = static_cast<int>(m.arg(0));
    if (c < 0 || c > 255) {
        m.set_return(static_cast<u64>(static_cast<u32>(c)));
        return;
    }
    m.set_return(static_cast<u32>(
        std::toupper(static_cast<unsigned char>(c))));
}

// strstr(const char* haystack, const char* needle) -> char*
void crt_strstr(Marshaler& m) {
    GuestAddr hay_addr = m.arg_ptr(0);
    GuestAddr ndl_addr = m.arg_ptr(1);
    if (hay_addr == 0 || ndl_addr == 0) { m.set_return(0); return; }
    auto rh = m.read_ansi_string(hay_addr);
    auto rn = m.read_ansi_string(ndl_addr);
    if (rh.is_err() || rn.is_err()) { m.set_return(0); return; }
    const char* found = std::strstr(rh.value().c_str(), rn.value().c_str());
    if (!found) { m.set_return(0); return; }
    usize offset = static_cast<usize>(found - rh.value().c_str());
    m.set_return(hay_addr + static_cast<GuestAddr>(offset));
}

// char* _strrev(char* str) -- reverse in place; terminator stays put.
// https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/strrev-wcsrev-mbsrev-mbsrev-l
void crt_strrev(Marshaler& m) {
    const GuestAddr str = m.arg_ptr(0);
    if (str == 0) { m.set_return(0); return; }
    auto r = m.read_ansi_string(str);
    if (r.is_err()) { m.set_return(str); return; }
    std::string s = r.value();
    std::reverse(s.begin(), s.end());
    for (size_t i = 0; i < s.size(); ++i) {
        (void)m.write_u8(str + static_cast<GuestAddr>(i),
                         static_cast<u8>(s[i]));
    }
    (void)m.write_u8(str + static_cast<GuestAddr>(s.size()), 0);
    m.set_return(str);
}

// wcscpy(wchar_t* dest, const wchar_t* src) -> wchar_t*
void crt_wcscpy(Marshaler& m) {
    GuestAddr dest = m.arg_ptr(0);
    GuestAddr src = m.arg_ptr(1);
    if (dest == 0 || src == 0) { m.set_return(dest); return; }
    // Copy 16-bit chars including null terminator
    for (usize i = 0; i < 65536; ++i) {
        auto ch = m.read_u16(src + static_cast<GuestAddr>(i * 2));
        u16 val = ch.is_ok() ? ch.value() : 0;
        (void)m.write_u16(dest + static_cast<GuestAddr>(i * 2), val);
        if (val == 0) break;
    }
    m.set_return(dest);
}

// int iswxdigit(wint_t c)
void crt_iswxdigit(Marshaler& m) {
    const u16 c = static_cast<u16>(m.arg(0) & 0xFFFFu);
    m.set_return(win_iswxdigit(static_cast<u32>(c)) ? 1 : 0);
}

// _mktemp lives with the rest of its family in io/crt_mktemp.cpp.

// wcsncpy(wchar_t* dest, const wchar_t* src, size_t count) -> wchar_t*
void crt_wcsncpy(Marshaler& m) {
    GuestAddr dest = m.arg_ptr(0);
    GuestAddr src = m.arg_ptr(1);
    usize count = static_cast<usize>(m.arg(2));
    if (dest == 0 || count == 0) { m.set_return(dest); return; }
    bool hit_null = false;
    for (usize i = 0; i < count; ++i) {
        u16 val = 0;
        if (!hit_null && src != 0) {
            auto ch = m.read_u16(src + static_cast<GuestAddr>(i * 2));
            val = ch.is_ok() ? ch.value() : 0;
            if (val == 0) hit_null = true;
        }
        (void)m.write_u16(dest + static_cast<GuestAddr>(i * 2), val);
    }
    m.set_return(dest);
}

// _itoa(int value, char* str, int radix) -> char*
void crt_itoa(Marshaler& m) {
    i32 value = static_cast<i32>(m.arg(0));
    GuestAddr str = m.arg_ptr(1);
    i32 radix = static_cast<i32>(m.arg(2));
    if (str == 0 || radix < 2 || radix > 36) { m.set_return(0); return; }
    char buf[34];
    bool neg = (value < 0 && radix == 10);
    u32 uval = neg ? static_cast<u32>(-value) : static_cast<u32>(value);
    int pos = 0;
    if (uval == 0) { buf[pos++] = '0'; }
    else {
        while (uval != 0) {
            u32 d = uval % static_cast<u32>(radix);
            buf[pos++] = static_cast<char>(d < 10 ? '0' + d : 'a' + d - 10);
            uval /= static_cast<u32>(radix);
        }
    }
    if (neg) buf[pos++] = '-';
    // Write reversed + NUL
    for (int i = 0; i < pos; ++i)
        (void)m.write_u8(str + static_cast<GuestAddr>(i), static_cast<u8>(buf[pos - 1 - i]));
    (void)m.write_u8(str + static_cast<GuestAddr>(pos), 0);
    m.set_return(str);
}

// _ltoa(long value, char* str, int radix) -> char* (same as _itoa for 32-bit)
void crt_ltoa(Marshaler& m) {
    i32 value = static_cast<i32>(m.arg(0));
    GuestAddr str = m.arg_ptr(1);
    i32 radix = static_cast<i32>(m.arg(2));
    if (str == 0 || radix < 2 || radix > 36) { m.set_return(0); return; }
    char buf[34];
    bool neg = (value < 0 && radix == 10);
    u32 uval = neg ? static_cast<u32>(-value) : static_cast<u32>(value);
    int pos = 0;
    if (uval == 0) { buf[pos++] = '0'; }
    else {
        while (uval != 0) {
            u32 d = uval % static_cast<u32>(radix);
            buf[pos++] = static_cast<char>(d < 10 ? '0' + d : 'a' + d - 10);
            uval /= static_cast<u32>(radix);
        }
    }
    if (neg) buf[pos++] = '-';
    for (int i = 0; i < pos; ++i)
        (void)m.write_u8(str + static_cast<GuestAddr>(i), static_cast<u8>(buf[pos - 1 - i]));
    (void)m.write_u8(str + static_cast<GuestAddr>(pos), 0);
    m.set_return(str);
}

// char* _i64toa(__int64 value, char* buffer, int radix) /
// char* _ui64toa(unsigned __int64 value, char* buffer, int radix) (Learn
// itoa family; crt_misc_gimp_probe, msvcrt.dll = ucrtbase.dll, x86 = x64):
// lowercase digits, a '-' only for a negative value in radix 10, errno
// untouched, the buffer returned. A radix outside 2..36 or a NULL buffer
// faults in both CRTs on Windows. x86 passes the value in two slots.
void crt_xtoa64(Marshaler& m, bool is_signed) {
    const bool x64 = m.cpu_is_64bit();
    const u64 value = x64 ? m.arg(0) : (static_cast<u64>(m.arg32(0)) | (static_cast<u64>(m.arg32(1)) << 32));
    const GuestAddr str = x64 ? m.arg_ptr(1) : m.arg32(2);
    const i32 radix = static_cast<i32>(x64 ? m.arg32(2) : m.arg32(3));
    if (str == 0 || radix < 2 || radix > 36) {
        (void)m.raise_access_violation(true, str);
        return;
    }
    const bool neg = is_signed && radix == 10 && static_cast<i64>(value) < 0;
    u64 uval = neg ? (~value + 1) : value;
    char buf[66];
    int pos = 0;
    do {
        const u64 d = uval % static_cast<u64>(radix);
        buf[pos++] = static_cast<char>(d < 10 ? '0' + d : 'a' + d - 10);
        uval /= static_cast<u64>(radix);
    } while (uval != 0);
    if (neg) buf[pos++] = '-';
    for (int i = 0; i < pos; ++i)
        (void)m.write_u8(str + static_cast<GuestAddr>(i), static_cast<u8>(buf[pos - 1 - i]));
    (void)m.write_u8(str + static_cast<GuestAddr>(pos), 0);
    m.set_return(str);
}
void crt_i64toa(Marshaler& m) { crt_xtoa64(m, true); }
void crt_ui64toa(Marshaler& m) { crt_xtoa64(m, false); }

// _ultoa(unsigned long value, char* str, int radix) -> char*
// https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/itoa-itow-i64toa-ui64toa-i64tow-ui64tow
void crt_ultoa(Marshaler& m) {
    u32 uval = static_cast<u32>(m.arg(0));
    GuestAddr str = m.arg_ptr(1);
    i32 radix = static_cast<i32>(m.arg(2));
    if (str == 0 || radix < 2 || radix > 36) { m.set_return(0); return; }
    char buf[34];
    int pos = 0;
    if (uval == 0) { buf[pos++] = '0'; }
    else {
        while (uval != 0) {
            u32 d = uval % static_cast<u32>(radix);
            buf[pos++] = static_cast<char>(d < 10 ? '0' + d : 'a' + d - 10);
            uval /= static_cast<u32>(radix);
        }
    }
    for (int i = 0; i < pos; ++i)
        (void)m.write_u8(str + static_cast<GuestAddr>(i), static_cast<u8>(buf[pos - 1 - i]));
    (void)m.write_u8(str + static_cast<GuestAddr>(pos), 0);
    m.set_return(str);
}

// wcschr -- wide string char search
void crt_wcschr(Marshaler& m) {
    GuestAddr str = m.arg_ptr(0);
    u16 ch = static_cast<u16>(m.arg(1));
    for (usize i = 0; i < 65536; ++i) {
        auto c = m.read_u16(str + static_cast<GuestAddr>(i * 2));
        if (c.is_err()) { m.set_return(0); return; }
        if (c.value() == ch) {
            m.set_return(static_cast<u64>(str + i * 2));
            return;
        }
        if (c.value() == 0) break;
    }
    m.set_return(0);
}

constexpr ExportRow<void> kCrtClassicStringExports[] = {
    row<void, crt_isascii>("__isascii", 0, 0),
    row<void, crt_isdigit>("isdigit", 0, 0),
    row<void, crt_ctype_classify<crt_ctype_isalpha>>("isalpha", 0, 0),
    row<void, crt_ctype_classify<crt_ctype_isprint>>("isprint", 0, 0),
    row<void, crt_ctype_classify<crt_ctype_isgraph>>("isgraph", 0, 0),
    row<void, crt_ctype_classify<crt_ctype_ispunct>>("ispunct", 0, 0),
    row<void, crt_ctype_classify<crt_ctype_iscntrl>>("iscntrl", 0, 0),
    row<void, crt_ctype_classify<crt_ctype_islower>>("islower", 0, 0),
    row<void, crt_ctype_classify<crt_ctype_isupper>>("isupper", 0, 0),
    row<void, crt_ctype_classify<crt_ctype_isxdigit>>("isxdigit", 0, 0),
    row<void, crt_tolower>("tolower", 0, 0),
    row<void, crt_isalnum>("isalnum", 0, 0),
    row<void, crt_isspace>("isspace", 0, 0),
    row<void, crt_isblank>("isblank", 0, 0),
    row<void, crt_toupper>("toupper", 0, 0),
    row<void, crt_strstr>("strstr", 0, 0),
    row<void, crt_strrev>("_strrev", 0, 0),
    row<void, crt_wcscpy>("wcscpy", 0, 0),
    row<void, crt_iswxdigit>("iswxdigit", 0, 0),
    row<void, crt_wcsncpy>("wcsncpy", 0, 0),
    row<void, crt_itoa>("_itoa", 0, 0),
    row<void, crt_ltoa>("_ltoa", 0, 0),
    row<void, crt_i64toa>("_i64toa", 0, 0),
    row<void, crt_ui64toa>("_ui64toa", 0, 0),
    row<void, crt_ultoa>("_ultoa", 0, 0),
    row<void, crt_wcschr>("wcschr", 0, 0),
};

}  // namespace

void add_crt_classic_string_exports(DllExports& exports) {
    append_rows(exports, kCrtClassicStringExports);
}

} // namespace vitreo::winapi::msvcrt
